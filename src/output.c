/* The output module: one file descriptor, one clock, two backends (05). The
   transcript writes human-readable text; the HID backend writes 8-byte USB
   boot-keyboard reports. Raw write(2) only, never stdio, so the cadence is not
   batched away. The US keymap lives in keys.c, shared with the parser. */

#include "output.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "keys.h"

/* Write every byte or fail; a short write is real on a pipe when a signal lands
   mid-write, and EINTR is the only benign error (05 §3). */
static Status write_bytes(Output *o, const void *buf, size_t n,
                          const char **err) {
  const char *p = buf;
  while (n) {
    ssize_t w = write(o->fd, p, n);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      o->write_failed = true; /* environmental, not a script fault */
      /* The hidg endpoint is only writable once the host has set a USB
         configuration. Until then write(2) gives ESHUTDOWN, which says nothing
         about the real cause: an unplugged cable, or a host not talking to us
         yet. USB Arsenal owns the gadget, so we only report, never recover. */
      if (errno == ESHUTDOWN)
        *err = "the host has not configured the gadget yet "
               "(is the cable plugged into a computer?)";
      else {
        snprintf(o->errbuf, sizeof o->errbuf, "output error: %s",
                 strerror(errno));
        *err = o->errbuf;
      }
      return ST_ERR;
    }
    p += w;
    n -= (size_t)w;
  }
  return ST_OK;
}

/* The live mirror runs only in --hid mode and only when not silenced: a dry run
   already writes the transcript to stdout, so there is nothing to mirror. */
static bool mirror_on(const Output *o) {
  return o->mode == OUT_HID && !o->quiet;
}

/* The stderr stream carries the live mirror and `echo`. Best effort by design:
   a closed or broken stderr must never fail a real HID run, so write errors are
   dropped and write_failed is left untouched (that flag is for the device and
   the transcript, which are real faults). `sbol` tracks whether the stream sits
   at the start of a line, so a marker or an echo can open on a fresh one. */
static void s_raw(const char *buf, size_t n) {
  while (n) {
    ssize_t w = write(STDERR_FILENO, buf, n);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      return; /* drop it: the mirror is never worth a failed run */
    }
    buf += w;
    n -= (size_t)w;
  }
}
static void s_write(Output *o, const char *buf, size_t n) {
  if (n == 0)
    return;
  s_raw(buf, n);
  o->sbol = buf[n - 1] == '\n';
}
static void s_ensure_bol(Output *o) {
  if (!o->sbol) {
    s_raw("\n", 1);
    o->sbol = true;
  }
}

/* The transcript stream (o->fd, stdout or -o FILE) is fallible: a dead reader
   is a real EPIPE the evaluator reports. These track `tbol` so a marker can
   open on its own line. */
static Status t_write(Output *o, const char *buf, size_t n, const char **err) {
  if (n == 0)
    return ST_OK;
  Status s = write_bytes(o, buf, n, err);
  if (s == ST_OK)
    o->tbol = buf[n - 1] == '\n';
  return s;
}
static Status t_ensure_bol(Output *o, const char **err) {
  if (o->tbol)
    return ST_OK;
  Status s = write_bytes(o, "\n", 1, err);
  if (s == ST_OK)
    o->tbol = true;
  return s;
}

/* The clock: a running absolute deadline so wake-up latency never accumulates
   (05 §5). A zero tick disables pacing outright, which is what the tests use.
 */
static void ts_add_ns(struct timespec *t, int64_t ns) {
  /* Split first: tv_nsec is a 32-bit long on armhf/i686, so a whole `sleep
     3000` in ns (3e9) would overflow it. Each part is now < 1e9, so one carry
     suffices. */
  t->tv_sec += (time_t)(ns / 1000000000);
  t->tv_nsec += (long)(ns % 1000000000);
  if (t->tv_nsec >= 1000000000L) {
    t->tv_nsec -= 1000000000L;
    t->tv_sec++;
  }
}
static int64_t ts_diff_ns(const struct timespec *a, const struct timespec *b) {
  return (int64_t)(a->tv_sec - b->tv_sec) * 1000000000LL +
         (a->tv_nsec - b->tv_nsec);
}
static void wait_tick(Output *o) {
  if (o->tick_ns == 0)
    return;
  if (!o->started) {
    clock_gettime(CLOCK_MONOTONIC, &o->next);
    o->started = true;
    return;
  }
  ts_add_ns(&o->next, o->tick_ns);
  int rc;
  do {
    rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &o->next, NULL);
  } while (rc == EINTR);
  /* After a suspend or a long stop the deadline is far in the past; resnap once
     instead of firing a burst of catch-up events. */
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if (ts_diff_ns(&now, &o->next) > 50 * o->tick_ns)
    o->next = now;
}

/* The marker a dry run (and the --hid live mirror) shows for a pause it would
   insert, on its own line. Best effort: a failed write here (a dead pipe) is
   caught by the next real emit, so pacing keeps its "cannot fail" contract.
   Nothing is printed for a zero pause, or under --quiet in --hid mode. */
static void pause_mark(Output *o, const char *verb, int64_t ms) {
  if (ms <= 0)
    return;
  char line[64];
  int n = snprintf(line, sizeof line, "[%s %" PRId64 "ms]\n", verb, ms);
  if (n <= 0)
    return;
  size_t len = (size_t)n < sizeof line ? (size_t)n : sizeof line - 1;
  if (o->mode == OUT_TRANSCRIPT) {
    const char *err = NULL;
    if (t_ensure_bol(o, &err) == ST_OK)
      (void)t_write(o, line, len, &err);
  } else if (mirror_on(o)) {
    s_ensure_bol(o);
    s_write(o, line, len);
  }
}

/* The raw absolute-deadline pause (05 §5). Clearing `started` makes the next
   key re-snap to now rather than add a tick to the old deadline (05 §6; a sleep
   500 then a key lands at 500 ms, not 520). */
static void pause_ms(Output *o, int64_t ms) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  ts_add_ns(&t,
            ms * 1000000); /* ms validated >= 0 and capped by the evaluator */
  int rc;
  do {
    rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
  } while (rc == EINTR);
  o->started = false;
}

/* The scripted default delay (the `delay` stmt): a gap inserted only BETWEEN
   output actions, before each action but the first, so it never pads the start
   or the end of a script. An explicit `sleep` is separate and adds on top of
   this (03 §4.1). The evaluator calls this once at the start of each output
   statement, so a multi-segment `type` is still one gap; a dry run shows it as
   a [delay Nms] marker. */
void out_action_gap(Output *o) {
  if (o->seen_action && o->default_delay > 0) {
    pause_mark(o, "delay", o->default_delay);
    pause_ms(o, o->default_delay);
  }
  o->seen_action = true;
}

/* `echo` goes to stderr in every mode (so it shows on the terminal without
   touching the host, the stdout/-o transcript, or the HID reports), and even
   under --quiet. out_echo_begin moves to a fresh line once per statement; the
   per-segment out_echo calls that follow must not, or an interpolated value
   would land on its own line. The trailing newline rides in the last segment,
   exactly as for `type`. */
void out_echo_begin(Output *o) {
  if (!o->s_echo_open) /* a prior `echo \c` is continued; a mirror partial is
                          not */
    s_ensure_bol(o);
}
void out_echo(Output *o, const char *bytes, size_t len) {
  s_write(o, bytes, len);
  o->s_echo_open = !o->sbol; /* set when this echo ended with \c (no newline) */
}

/* Before a runtime-error diagnostic (also on stderr) prints, close any partial
   line the live mirror or an `echo \c` left open, so the diagnostic starts
   clean. A no-op when already at the start of a line. */
void out_newline_guard(Output *o) { s_ensure_bol(o); }

bool out_open(Output *o, OutMode mode, const char *path, int64_t tick_ms) {
  signal(SIGPIPE, SIG_IGN); /* a dead transcript reader becomes EPIPE, handled
                               as a runtime error */
  memset(o, 0, sizeof *o);
  o->mode = mode;
  o->tbol = true; /* both human streams start at the beginning of a line */
  o->sbol = true;
  if (tick_ms < 0)
    tick_ms = 0;
  if (tick_ms > OUT_MS_MAX)
    tick_ms = OUT_MS_MAX;
  o->tick_ns = tick_ms * 1000000;

  if (mode == OUT_HID) {
    /* A device node: USB Arsenal created it, we do not. Open read-write so the
       host's LED output report can be read back (the `*_on` reads); fall back
       to write-only if the node is not readable, since reliable typing matters
       more than the reads, which then fail loudly at the reading statement. */
    o->fd = open(path, O_RDWR);
    o->can_read = (o->fd >= 0);
    if (o->fd < 0)
      o->fd = open(path, O_WRONLY);
  } else if (path) {
    o->fd = open(path, O_WRONLY | O_APPEND | O_CREAT,
                 0644); /* O_APPEND makes concurrent runs interleave cleanly */
  } else {
    o->fd = STDOUT_FILENO;
  }
  return o->fd >= 0;
}

void out_close(Output *o) {
  /* Never leave the host with a key stuck down: a script that ends (or dies on
     a runtime error) while something is held gets one all-up report. Best
     effort; a dead gadget has nothing left to release. Signals still skip this
     (05 §7). */
  bool held = o->held_mod != 0;
  for (int k = 0; k < 6; k++)
    held = held || o->held_key[k] != 0;
  if (o->mode == OUT_HID && o->fd >= 0 && held) {
    static const uint8_t up[8] = {0};
    const char *err;
    (void)write_bytes(o, up, sizeof up, &err);
  }
  if (o->fd >= 0 && o->fd != STDOUT_FILENO)
    close(o->fd);
  o->fd = -1;
}

/* HID report builders (05 §2). Every report starts from the held set; a press
   adds this event's keys on top, a release report is the held set alone. */
static Status write_report(Output *o, uint8_t mods, const uint8_t *usages,
                           int n, const char **err) {
  uint8_t rep[8] = {0};
  rep[0] = (uint8_t)(o->held_mod | mods);
  int slot = 0;
  for (int k = 0; k < 6; k++)
    if (o->held_key[k])
      rep[2 + slot++] = o->held_key[k];
  for (int k = 0; k < n; k++) {
    if (slot >= 6) {
      *err = "too many keys held (max 6)";
      return ST_ERR;
    }
    rep[2 + slot++] = usages[k];
  }
  return write_bytes(o, rep, sizeof rep, err);
}
static Status
write_held(Output *o,
           const char **err) { /* the current held set as one report */
  return write_report(o, 0, NULL, 0, err);
}

/* Format an action marker like [ctrl + c] or [hold shift] into line. */
static int fmt_tag(char *line, size_t cap, const char *verb, const Str *text) {
  return text ? snprintf(line, cap, "[%s%.*s]\n", verb, (int)text->len, text->p)
              : snprintf(line, cap, "[%s]\n", verb);
}
/* Emit an action marker to whichever human stream is live: the transcript
   (fallible) in a dry run, or the stderr mirror (best effort) in --hid mode,
   each on its own line. Under --quiet in --hid mode nothing is emitted. Returns
   the transcript write status so a dead reader is reported; the mirror cannot
   fail. */
static Status emit_marker(Output *o, const char *verb, const Str *text,
                          const char **err) {
  char line[256];
  int n = fmt_tag(line, sizeof line, verb, text);
  if (n < 0) {
    *err = "output error: formatting";
    return ST_ERR;
  }
  size_t len = (size_t)n < sizeof line ? (size_t)n : sizeof line - 1;
  if (o->mode == OUT_TRANSCRIPT) {
    Status s = t_ensure_bol(o, err);
    if (s != ST_OK)
      return s;
    return t_write(o, line, len, err);
  }
  if (mirror_on(o)) {
    s_ensure_bol(o);
    s_write(o, line, len);
  }
  return ST_OK;
}

/* Decode one UTF-8 scalar at bytes[i] (i < len). Returns the byte length
   consumed
   (>= 1) and sets *cp. A malformed lead, a bad continuation, or a scalar
   truncated at the end passes through as a single raw byte: this layer never
   errors on bytes, only the keymap does. */
static int decode_utf8(const char *bytes, size_t len, size_t i, uint32_t *cp) {
  unsigned char b = (unsigned char)bytes[i];
  int cplen;
  uint32_t c;
  if (b < 0x80) {
    cplen = 1;
    c = b;
  } else if (b >= 0xC0 && b <= 0xDF) {
    cplen = 2;
    c = b & 0x1Fu;
  } else if (b >= 0xE0 && b <= 0xEF) {
    cplen = 3;
    c = b & 0x0Fu;
  } else if (b >= 0xF0 && b <= 0xF7) {
    cplen = 4;
    c = b & 0x07u;
  } else {
    cplen = 1;
    c = b;
  } /* malformed lead, pass singly */
  if (i + (size_t)cplen > len) {
    *cp = b;
    return 1;
  } /* truncated at the end */
  for (int k = 1; k < cplen; k++) {
    unsigned char cc = (unsigned char)bytes[i + (size_t)k];
    if ((cc & 0xC0u) != 0x80u) {
      *cp = b;
      return 1;
    } /* bad continuation */
    c = (c << 6) | (cc & 0x3Fu);
  }
  *cp = c;
  return cplen;
}

static bool usage_in(const uint8_t *set, int n, uint8_t u) {
  for (int k = 0; k < n; k++)
    if (set[k] == u)
      return true;
  return false;
}

/* --ultra (HID, typed characters only). A boot-keyboard report can carry six
   key usages, and the host generates a character on each usage's down-edge. So
   a run of distinct characters that share one modifier can ride in a single
   report: the host sees up to six down-edges in one USB poll instead of one. A
   frame breaks on a modifier change (the report has one modifier byte), on a
   repeated usage (a key present twice is still one key), or at six keys.
   Consecutive frames roll with no release between them when they share no
   usage: the next report drops the old keys (up-edges) and adds the new ones
   (down-edges) in the same poll. A shared usage forces a release first, so
   every character keeps its own down-edge. This reaches ~6x on runs of distinct
   unshifted keys and falls back to the --fast rate on text full of repeats or
   shifted keys. Order within a report is honoured by Linux evdev; some hosts
   may reorder a multi-key frame, so the gain is a benchmark, not a promise. */
static Status out_type_ultra(Output *o, const char *bytes, size_t len,
                             const char **err) {
  uint8_t prev[6];
  int prev_n = 0; /* the typed keys the last report left pressed */
  size_t i = 0;
  while (i < len) {
    uint32_t cp;
    int cplen = decode_utf8(bytes, len, i, &cp);
    CharKey ck = char_key((int)cp);
    if (!ck.ok) {
      if (prev_n) {
        Status s = write_held(o, err);
        if (s != ST_OK)
          return s;
      }
      snprintf(o->errbuf, sizeof o->errbuf, "no %s-layout key for U+%04" PRIX32,
               key_layout_name(), cp);
      *err = o->errbuf;
      return ST_ERR; /* same message and partial-output behaviour as the slow
                        path */
    }

    uint8_t frame[6];
    int frame_n = 0;
    uint8_t frame_mod = ck.mod;
    do {
      frame[frame_n++] = ck.usage;
      if (mirror_on(
              o)) { /* real-time view, one char at a time (see out_type) */
        s_write(o, bytes + i, (size_t)cplen);
        o->s_echo_open = false;
      }
      i += (size_t)cplen;
      if (frame_n == 6 || i >= len)
        break;
      cplen = decode_utf8(bytes, len, i, &cp);
      ck = char_key((int)cp);
    } while (ck.ok && ck.mod == frame_mod &&
             !usage_in(frame, frame_n, ck.usage));

    if (prev_n) {
      bool share = false;
      for (int k = 0; k < frame_n && !share; k++)
        share = usage_in(prev, prev_n, frame[k]);
      if (share) {
        Status s = write_held(o, err);
        if (s != ST_OK)
          return s;
      }
    }
    wait_tick(o);
    Status s = write_report(o, frame_mod, frame, frame_n, err);
    if (s != ST_OK)
      return s;
    memcpy(prev, frame, (size_t)frame_n);
    prev_n = frame_n;
  }
  if (prev_n)
    return write_held(o, err); /* let go of the last frame */
  return ST_OK;
}

Status out_type(Output *o, const char *bytes, size_t len, const char **err) {
  if (o->mode == OUT_HID && o->ultra)
    return out_type_ultra(o, bytes, len, err);
  size_t i = 0;
  uint8_t cur_usage =
      0; /* --fast: the typed key still held from the previous char */
  bool pressed = false;
  while (i < len) {
    uint32_t cp;
    int cplen = decode_utf8(bytes, len, i, &cp);

    wait_tick(o);
    if (o->mode == OUT_TRANSCRIPT) {
      Status s = t_write(o, bytes + i, (size_t)cplen, err);
      if (s != ST_OK)
        return s;
    } else {
      CharKey ck = char_key((int)cp);
      if (!ck.ok) {
        if (pressed)
          write_held(o, err); /* do not leave a key reported as held */
        snprintf(o->errbuf, sizeof o->errbuf,
                 "no %s-layout key for U+%04" PRIX32, key_layout_name(), cp);
        *err = o->errbuf;
        return ST_ERR;
      }
      /* Mirror the character to stderr as it is typed, so a real run reads like
         the dry-run transcript in real time (unless --quiet). After the keymap
         check, so an unmappable character is not mirrored; a device-write
         failure right after is reported immediately, on its own line. */
      if (mirror_on(o)) {
        s_write(o, bytes + i, (size_t)cplen);
        o->s_echo_open = false; /* a following echo breaks to its own line */
      }
      uint8_t usage = ck.usage;
      if (o->fast) {
        /* Roll one key into the next: a report that drops the old usage
           and adds the new one is a release and a press in a single poll.
           Only a repeat of the same usage needs its own release first, so
           the host sees a fresh down-edge (its own key never lifted). */
        if (pressed && usage == cur_usage) {
          Status s = write_held(o, err);
          if (s != ST_OK)
            return s;
        }
        Status s = write_report(o, ck.mod, &usage, 1, err);
        if (s != ST_OK)
          return s;
        cur_usage = usage;
        pressed = true;
      } else {
        Status s = write_report(o, ck.mod, &usage, 1, err); /* press */
        if (s != ST_OK)
          return s;
        s = write_held(o, err); /* release back to the held set */
        if (s != ST_OK)
          return s;
      }
    }
    i += (size_t)cplen;
  }
  if (pressed)
    return write_held(o, err); /* release the last typed key (fast mode) */
  return ST_OK;
}

Status out_chord(Output *o, const Str *text, uint8_t mods,
                 const uint8_t *usages, int n, const char **err) {
  wait_tick(o);
  Status s = emit_marker(o, "", text, err); /* [ctrl + c] on its own line */
  if (s != ST_OK)
    return s;
  if (o->mode == OUT_TRANSCRIPT)
    return ST_OK;
  s = write_report(o, mods, usages, n, err); /* press */
  if (s != ST_OK)
    return s;
  return write_held(o, err); /* release */
}

/* hold: add the keys to the persistent held set (idempotent), then emit the set
   so the host sees them go down and keep them down until released. */
Status out_hold(Output *o, const Str *text, uint8_t mods, const uint8_t *usages,
                int n, const char **err) {
  for (int k = 0; k < n; k++) {
    bool present = false;
    int free_slot = -1;
    for (int j = 0; j < 6; j++) {
      if (o->held_key[j] == usages[k]) {
        present = true;
        break;
      }
      if (o->held_key[j] == 0 && free_slot < 0)
        free_slot = j;
    }
    if (present)
      continue;
    if (free_slot < 0) {
      *err = "too many keys held (max 6)";
      return ST_ERR;
    }
    o->held_key[free_slot] = usages[k];
  }
  o->held_mod = (uint8_t)(o->held_mod | mods);

  wait_tick(o);
  Status s = emit_marker(o, "hold ", text, err);
  if (s != ST_OK)
    return s;
  if (o->mode == OUT_TRANSCRIPT)
    return ST_OK;
  return write_held(o, err);
}

Status out_release(Output *o, const Str *text, uint8_t mods,
                   const uint8_t *usages, int n, bool all, const char **err) {
  if (all) {
    o->held_mod = 0;
    memset(o->held_key, 0, sizeof o->held_key);
  } else {
    /* Validate first so a half-done release never reaches the held set. */
    if ((o->held_mod & mods) != mods) {
      *err = "release of key that is not held";
      return ST_ERR;
    }
    for (int k = 0; k < n; k++) {
      bool found = false;
      for (int j = 0; j < 6; j++)
        if (o->held_key[j] == usages[k]) {
          found = true;
          break;
        }
      if (!found) {
        *err = "release of key that is not held";
        return ST_ERR;
      }
    }
    o->held_mod = (uint8_t)(o->held_mod & ~mods);
    for (int k = 0; k < n; k++)
      for (int j = 0; j < 6; j++)
        if (o->held_key[j] == usages[k]) {
          o->held_key[j] = 0;
          break;
        }
  }

  wait_tick(o);
  Status s = all ? emit_marker(o, "release all", NULL, err)
                 : emit_marker(o, "release ", text, err);
  if (s != ST_OK)
    return s;
  if (o->mode == OUT_TRANSCRIPT)
    return ST_OK;
  return write_held(o, err);
}

void out_sleep_ms(Output *o, int64_t ms) {
  pause_mark(o, "sleep", ms); /* a dry run shows the explicit pause too */
  pause_ms(o, ms);
}

void out_set_default_delay(Output *o, int64_t ms) { o->default_delay = ms; }

/* The in-script twin of -d: ms is capped by the evaluator, so ms * 1e6 stays in
   range (05 §8). Zero disables the per-event tick, exactly like -d 0. */
void out_set_tick(Output *o, int64_t ms) { o->tick_ns = ms * 1000000; }

/* The in-script twins of --fast / --ultra. Only the HID backend reads these;
   ultra still wins over fast in out_type. */
void out_set_fast(Output *o, bool on) { o->fast = on; }
void out_set_ultra(Output *o, bool on) { o->ultra = on; }

/* Read the live settings back so a script can snapshot and restore them (the
   mirror of the statements above). tick is stored as ns but only ever set as a
   whole number of ms, so the division is exact; the modes report 0/1 to match
   how they are written. */
int64_t out_delay_ms(const Output *o) { return o->default_delay; }
int64_t out_tick_ms(const Output *o) { return o->tick_ns / 1000000; }
int64_t out_fast(const Output *o) { return o->fast ? 1 : 0; }
int64_t out_ultra(const Output *o) { return o->ultra ? 1 : 0; }

/* Drain every output report the host has queued, keeping the last one as the
   current LED state. The host sends a report only when a lock key's LED
   changes, so between changes there is nothing to read and the cache stands. A
   zero poll timeout makes this a non-blocking peek, so it never stalls the
   script; the write path stays blocking and untouched. The LED bitmap is the
   last byte of the report, which also skips a leading report-ID byte if the
   descriptor has one. */
static void drain_led(Output *o) {
  struct pollfd pfd = {.fd = o->fd, .events = POLLIN};
  while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
    uint8_t buf[8];
    ssize_t n = read(o->fd, buf, sizeof buf);
    if (n <= 0)
      break;
    o->led_state = buf[n - 1];
  }
}

Status out_led(Output *o, int bit, bool *val, const char **err) {
  if (o->mode != OUT_HID) {
    *err = "cannot read host LEDs in a dry run (use --hid)";
    return ST_ERR;
  }
  if (!o->can_read) {
    *err = "the gadget node opened write-only, so its LEDs cannot be read";
    return ST_ERR;
  }
  drain_led(o);
  *val = (((unsigned)o->led_state >> bit) & 1u) != 0;
  return ST_OK;
}

/* Wait until the host echoes the lock key we just toggled, or timeout_ms
   elapses, updating led_state from every report seen. Event-driven: poll blocks
   until a report or the remaining time, so it returns on the host's real
   latency (tens of ms) rather than a fixed pad. The return and what counts as
   the echo depend on bit:
   bit >= 0: returns true only when a report flips that LED. A report that does
   not flip it, a late or stray echo of an earlier toggle (e.g. a NumLock
   restore landing in the ScrollLock wait), is absorbed into led_state and the
   wait goes on. Flip detection (XOR of prev and new) is what lets this work
   regardless of the key's initial state.
   bit < 0: returns true on any report, without caring which bit moved; used
   only to drain a restore tap's echo, where the exact bit does not matter. */
static bool wait_led_report(Output *o, int bit, int64_t timeout_ms) {
  struct timespec deadline;
  clock_gettime(CLOCK_MONOTONIC, &deadline);
  ts_add_ns(&deadline, timeout_ms * 1000000);
  for (;;) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t remain_ms = ts_diff_ns(&deadline, &now) / 1000000;
    if (remain_ms <= 0)
      return false;
    struct pollfd pfd = {.fd = o->fd, .events = POLLIN};
    int r = poll(&pfd, 1, (int)remain_ms);
    if (r > 0 && (pfd.revents & POLLIN)) {
      uint8_t buf[8];
      ssize_t n = read(o->fd, buf, sizeof buf);
      if (n > 0) {
        uint8_t prev = o->led_state;
        o->led_state = buf[n - 1];
        if (bit < 0 || ((unsigned)(prev ^ o->led_state) >> bit) & 1u)
          return true;
      }
    }
    /* r == 0: timed out, the loop re-checks and returns false. r < 0 on EINTR:
       just retry against the same deadline. */
  }
}

/* Tap a lock key: one press report, one release. No wait_tick; detection is not
   paced typing, and the pacing would only slow it down. */
static Status tap_key(Output *o, uint8_t usage, const char **err) {
  Status st = write_report(o, 0, &usage, 1, err);
  if (st != ST_OK)
    return st;
  return write_report(o, 0, NULL, 0, err);
}

#define OS_PROBE_TIMEOUT_MS                                                    \
  600 /* ceiling, and the timeout for the first (caps)                         \
         probe, before we have calibrated */
#define OS_ECHO_MULT                                                           \
  5 /* no-echo timeout = this x the measured caps                              \
       echo latency: a reflected key answers about                             \
       as fast as Caps did */
#define OS_ECHO_MIN_MS                                                         \
  120 /* ... floored here so a sub-ms echo does not                            \
         make the wait too twitchy */

/* Toggle a lock key and report whether the host echoes an LED report for it,
   i.e. whether the host reflects that key, waiting at most timeout_ms. Clears
   any stale queued report first, so the only report that can arrive is the echo
   of this toggle. On a write failure *st carries the error; the caller returns
   it. */
static bool key_is_reflected(Output *o, uint8_t usage, int bit,
                             int64_t timeout_ms, const char **err, Status *st) {
  drain_led(o); /* discard anything stale so we only see this toggle's echo */
  if ((*st = tap_key(o, usage, err)) != ST_OK)
    return false;
  return wait_led_report(o, bit, timeout_ms);
}

/* The LED-reflection heuristic is borrowed from flipper_suite's
   flipperpwn/os_detect.c and SparkType; see docs/developer/09-references.md. */
Status out_detect_os(Output *o, const char **name, const char **err) {
  if (o->os_name) { /* detected once already; do not re-toggle the keys */
    *name = o->os_name;
    return ST_OK;
  }
  if (o->mode != OUT_HID) {
    *err = "cannot detect the host OS in a dry run (use --hid)";
    return ST_ERR;
  }
  if (!o->can_read) {
    *err = "the gadget node opened write-only, so the host OS cannot be read";
    return ST_ERR;
  }

  /* USB HID usages for the lock keys (keys.c). */
  const uint8_t CAPS = 0x39, NUM = 0x53, SCROLL = 0x47;
  Status st;

  /* Connectivity and calibration: toggling CapsLock must make the host echo an
     LED report (all of Windows, macOS and Linux reflect CapsLock). No flip of
     the Caps LED means the USB HID stack is not active, so there is nothing to
     detect. Keying off the bit *flip* (not its value) is what makes this work
     when a lock key starts on, and it absorbs stray echoes that would otherwise
     shorten the calibration. We also time how long the echo takes, to size the
     timeout for the probes that must wait out a *missing* echo below: a
     reflected key answers about as fast as Caps did, so a few times that
     latency is a confident "nothing is coming", far quicker than a fixed
     ceiling. */
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  bool caps_reflected =
      key_is_reflected(o, CAPS, LED_CAPS, OS_PROBE_TIMEOUT_MS, err, &st);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  if (!caps_reflected) {
    if (st != ST_OK)
      return st;
    (void)tap_key(o, CAPS, err); /* best-effort undo, ignore failure */
    *name = "unknown";           /* not cached: a later read retries */
    return ST_OK;
  }
  int64_t probe_ms = (ts_diff_ns(&t1, &t0) / 1000000) * OS_ECHO_MULT;
  if (probe_ms < OS_ECHO_MIN_MS)
    probe_ms = OS_ECHO_MIN_MS;
  if (probe_ms > OS_PROBE_TIMEOUT_MS)
    probe_ms = OS_PROBE_TIMEOUT_MS;

  if ((st = tap_key(o, CAPS, err)) != ST_OK) /* restore */
    return st;
  wait_led_report(o, -1, probe_ms); /* consume the restore's echo */

  const char *result;

  /* NumLock: macOS ignores it on an external keyboard, so no echo -> macOS. */
  bool num_reflected = key_is_reflected(o, NUM, LED_NUM, probe_ms, err, &st);
  if (st != ST_OK)
    return st;
  if (!num_reflected) {
    result = "macos"; /* nothing changed, so nothing to restore */
  } else {
    if ((st = tap_key(o, NUM, err)) != ST_OK) /* restore */
      return st;
    wait_led_report(o, -1, probe_ms);

    /* ScrollLock: Windows reflects it, most Linux desktops do not. */
    bool scroll_reflected =
        key_is_reflected(o, SCROLL, LED_SCROLL, probe_ms, err, &st);
    if (st != ST_OK)
      return st;
    if (scroll_reflected) {
      if ((st = tap_key(o, SCROLL, err)) != ST_OK) /* restore */
        return st;
      wait_led_report(o, -1, probe_ms);
      result = "windows";
    } else {
      result = "linux";
    }
  }

  o->os_name = result; /* cache the definite result */
  *name = result;
  return ST_OK;
}
