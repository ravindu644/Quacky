# 05 · Output and timing

All I/O lives in one module, `output.c`. It owns the file descriptor, the clock, the
keymap lookups, and the persistent held-key state. The language layer (03) never touches bytes; it
calls `out_type`, `out_chord`, `out_hold`, `out_release`, `out_sleep_ms` and
`out_set_default_delay`, and the module decides whether that becomes HID reports or a
transcript.

## 1. Two backends, one interface

The semantics are identical in both backends; only the bytes differ.

| Backend | Selected by | Writes |
|---|---|---|
| **transcript** | default, or `-o FILE` | human-readable text: `type` output verbatim, every key action as a tag, every inserted pause as a `[sleep Nms]` / `[delay Nms]` marker |
| **HID** | `--hid /dev/hidgN` | 8-byte USB boot-keyboard reports |

A third mode, `--check`, runs the lexer and parser only, prints the first error or nothing,
and exits 2 or 0 without opening any output. The ordinary "syntax error ⇒ no output" guarantee
(06) means a check is also implied by every normal run.

Alongside the backend's own `fd` there is a second, always-stderr stream for text meant for the
operator, not the host: `echo`, and the live mirror of a real run. `echo` writes to it in every
mode. In `--hid` mode (unless `--quiet`) the backend also mirrors each keystroke and marker to it as
they are sent, so a real run reads like its own dry-run transcript in real time; the device `fd`
still gets only reports, so `.hid` output and the tests are unaffected. This stream is best effort,
a closed stderr never fails a run, and it never carries the transcript that golden `.out` files
compare (that stays on stdout/`-o`). Two line-position bits, `tbol` (the transcript `fd`) and `sbol`
(stderr), let a marker or an `echo` open on a fresh line; `s_echo_open` distinguishes a partial line
left by `echo \c` (the next `echo` continues it) from one left by the mirror (the next `echo`
breaks). `--quiet` only silences the mirror; `echo` always prints.

```c
typedef enum { OUT_TRANSCRIPT, OUT_HID } OutMode;

typedef struct {
    int             fd;            // -1 until opened
    OutMode         mode;
    struct timespec next;          // absolute deadline of the next key event, CLOCK_MONOTONIC
    long            tick_ns;       // default 5 * 1000 * 1000, from -d
    int64_t         default_delay; // ms gap between output actions (before each but the first), from `delay`; 0 = off
    bool            seen_action;   // an output action has run, so the next one owes the gap
    bool            started;       // first emit initialises `next`
    uint8_t         held_mod;      // modifier bits currently held by `hold`
    uint8_t         held_key[6];   // non-modifier usages currently held; 0 = empty slot
} Output;
```

### 1.1 Opening

```
--hid DEV : fd = open(DEV, O_RDWR)                             // a device node: no O_APPEND, no O_CREAT
            can_read = (fd >= 0); if that failed, retry open(DEV, O_WRONLY)  // read-back is a bonus, typing is not
            failure → usage-level error, exit 64+ (06)
-o FILE   : fd = open(FILE, O_WRONLY | O_APPEND | O_CREAT, 0644), mode = transcript
no -o     : fd = STDOUT_FILENO, mode = transcript
```

- Open once at startup, before the first statement runs, so a bad path or an absent gadget
  node fails before any key is pressed.
- `O_APPEND` on a transcript file makes "seek to end + write" atomic per `write(2)`, so a
  second Quacky process appending to the same file interleaves cleanly. A device node is not
  opened `O_APPEND`: reports must land at the position the gadget expects, and the node is not
  created if missing (that is USB Arsenal's job).
- Never wrap the fd in `FILE*`. stdio buffering would batch reports and destroy the cadence;
  raw `write(2)` gives ordered, unbuffered delivery for free.

## 2. The HID report

The USB boot-keyboard report is 8 bytes:

```
byte 0 : modifier bitmap (OR of the held modifiers and this event's modifiers)
byte 1 : reserved, always 0
byte 2 : key usage, slot 1
byte 3 : key usage, slot 2
 …
byte 7 : key usage, slot 6
```

**Modifier bitmap (byte 0):** `ctrl` 0x01, `shift` 0x02, `alt` 0x04, `super` 0x08,
`altgr` 0x40. These are the left-side bits plus right-alt; aliases collapse onto the same bit
(§6.1 of 01).

A key event is **two writes**: the press report, then a release report. The release report is
*not* always zero: it is whatever the `hold` set still holds (`held_mod` + `held_key`). With an
empty held set the release is eight zero bytes, matching a normal keyboard letting go.

```c
static uint8_t base_mod(const Output *o) { return o->held_mod; }                 // start every report from the held set
// press(mods, usages[n]):  report[0] = base_mod|mods; copy held_key then usages into slots 2..7; write(8)
// release():               report[0] = base_mod;      copy held_key into slots 2..7;             write(8)
```

- **Six-key rollover.** Slots 2..7 hold at most six non-modifier usages. A chord (plus the held
  set) that needs more than six is a runtime error (`too many keys held (max 6)`), not a
  silently dropped key.
- There is no inter-report dwell by default; back-to-back press and release writes give the
  host a distinct down then up event. A small fixed gap is a one-line tuning knob if a target
  drops fast events, but the reference protocol uses none.
- **`--fast` rollover (opt-in, typed characters only).** Each character is normally two reports, press
  then release, and the USB interrupt endpoint polls about once per millisecond, so ~2 ms per
  character is the wall. With `--fast`, `out_type` rolls one key into the next: a report that
  drops the old usage and adds the new one is a release and a press in a single poll, so a run of
  distinct keys costs one report each. A repeat of the same usage (including the same key with a
  different shift, like `aA`) still gets its own release first, so the host sees a fresh
  down-edge, and the last key is released when the run ends. This roughly halves the reports
  (measured ~2x throughput) and is off by default, so the default byte stream is unchanged.
- **`--ultra` frame packing (opt-in, typed characters only).** A report has six key slots and one
  modifier byte, and the host generates a character on each slot's down-edge. So a run of distinct
  characters that share a modifier can ride in one report: `out_type_ultra` fills a frame greedily
  and emits up to six keys at once, and the host sees up to six down-edges in a single USB poll. A
  frame breaks on a modifier change, a repeated usage (a key present twice is still one key), or at
  six slots. Consecutive frames roll with no release between them when they share no usage; the next
  report drops the old slots (up-edges) and adds the new ones (down-edges) in the same poll. A shared
  usage forces a release report first so the repeated character keeps its own down-edge. The result
  is up to ~6x on runs of distinct unshifted characters (the typing-test alphabet
  `abc…xyz0-9 -=;',./` is the best case) and degrades to the `--fast` rate on prose full of repeats
  or shifted keys. `--ultra` takes precedence over `--fast`. The one assumption it adds: the host
  must process the key slots in report order, which Linux evdev does; a host that reorders a
  multi-key report would type the frame scrambled, so this is a benchmark mode, not the safe default.
  Correctness is pinned by the `rollover.ultra.hid` golden (08), which captures the shift-break,
  the roll, and the repeat-break in one line.
- **In-script toggles.** `fastmode N` and `ultramode N` set `o->fast` / `o->ultra` mid-run through
  `out_set_fast` / `out_set_ultra` (03), the script-level twins of `--fast` / `--ultra`. They write
  the same bits the flags do, so the precedence above is unchanged, and they matter only on the HID
  backend. 08 asserts a statement run produces byte-identical HID to the matching flag.

## 3. What each call emits

```c
Status out_type   (Output *o, const char *bytes, size_t len, const char **err);
Status out_chord  (Output *o, const Str *text, uint8_t mods, const uint8_t *usages, int n, const char **err);
Status out_hold   (Output *o, const Str *text, uint8_t mods, const uint8_t *usages, int n, const char **err);
Status out_release(Output *o, const Str *text, uint8_t mods, const uint8_t *usages, int n, bool all, const char **err);
```

The fallible calls return a `Status` and set `*err` (mirroring `int_op`) rather than reaching
into the evaluator, so `output.c` depends on nothing above it: the evaluator turns an `ST_ERR`
into a runtime error at the offending statement's line/col, including I/O failures (EPIPE/EIO),
the unmappable-character and six-key-rollover errors, and `release` of an unheld key. The `text`
argument is the chord's source span (e.g. "ctrl + c"), carried on the `Chord` so the transcript
can tag the action without reverse-mapping usages to names.

`out_type` splits `bytes` into UTF-8 code points (a byte `< 0x80` is one char; `0xC0..0xDF`
leads 2, `0xE0..0xEF` 3, `0xF0..0xF7` 4; malformed bytes are treated singly, never an error at
this layer). For each code point it waits one tick, then:

| Backend | `out_type` code point | `out_chord` / `out_hold` / `out_release` |
|---|---|---|
| **HID** | look up (mod, usage) in the selected layout's map (§4); press then release. Unmapped → runtime error `no US-layout key for U+XXXX` (`DE` under `--layout DE`) | build the report from `mods` + `usages`, press then release; `hold`/`release` mutate the held set and re-emit it |
| **transcript** | write the code point's bytes verbatim (so existing `type` golden files are unchanged) | write a tag: `[ctrl + c]`, `[hold shift]`, `[release shift]`, `[release all]`, each on its own line |

```c
static void write_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; die_io(errno); }   // EPIPE → runtime error path, §7
        p += w; n -= (size_t)w;
    }
}
```

Short writes are real on pipes/FIFOs when a signal arrives mid-write; a device node or regular
file short-writes only on error. The loop costs nothing and removes both cases. musl's `write`
is a direct syscall wrapper (`musl/src/unistd/write.c:4-7`), nothing hidden.

## 4. The keymaps and HID usages

A static table maps each printable US-ASCII code point to `{ modifier, usage }`. Uppercase and
shifted symbols carry the Shift bit in the modifier field; there is no runtime shift logic. A
few control characters map to named keys so `type` works end to end: `\n` → `enter` (0x28),
`\t` → `tab` (0x2b), `\b` → `backspace` (0x2a). Everything else with no US key is the runtime
error above. The table lives in `keys.c` next to the key-name table.

**Layouts.** `--layout DE` switches `char_key` to a German QWERTZ (ISO) table, behind the same
lookup, so the parser and both `type` paths pick it up with no other change. HID carries key
positions and the host's layout turns them into glyphs, so the flag has to match the host; Quacky
cannot detect or change it. Decisions:

- **Picked once, before parsing.** `main` calls `key_set_layout` while reading flags, so the parser's
  chord resolution and `out_type` agree. Single-character chord keys follow the layout (`ctrl + z`
  presses the key a German host reads as Z); named keys are positions and never move. A flag, not
  a statement: the host's layout is a property of the target, not of the script.
- **Only shared keys fall back to US.** Letters (bar Y/Z, which swap), digits, space and the
  control characters sit on the same keys in both layouts and reuse the US table. Every other
  character is listed in the DE table or is unmappable; falling back to a US punctuation usage
  would type a different glyph on the host.
- **AltGr is `0x40`,** the right-Alt bit, as the existing `altgr` modifier already sends.
- **Windows and Linux positions only.** macOS's German layout reaches the third-level symbols with
  Option on other keys (`@` is Option+L) and swaps usages 0x35 and 0x64 on ISO keyboards. A Mac
  table would be a third layout; nobody has asked for it, so DE documents the limit instead.
- **Dead keys are rejected.** `^`, `` ` `` and `´` type nothing on their own on a German host;
  sending them would compose with whatever comes next. They are unmappable instead.
- **The error names the layout** (`no DE-layout key for U+XXXX`) via `key_layout_name`.

A further layout is another `xx_char_key` table and one more name in `key_set_layout`.

**Representative usages (USB HID Usage Page 0x07):**

| Key | Usage | Key | Usage |
|---|---|---|---|
| `a`–`z` | 0x04–0x1d | `enter` | 0x28 |
| `1`–`9` | 0x1e–0x26 | `esc` | 0x29 |
| `0` | 0x27 | `backspace` | 0x2a |
| `tab` | 0x2b | `space` | 0x2c |
| `capslock` | 0x39 | `f1`–`f12` | 0x3a–0x45 |
| `printscreen` | 0x46 | `scrolllock` | 0x47 |
| `pause` | 0x48 | `insert` | 0x49 |
| `home` | 0x4a | `pageup` | 0x4b |
| `delete` | 0x4c | `endkey` | 0x4d |
| `pagedown` | 0x4e | `right` | 0x4f |
| `left` | 0x50 | `down` | 0x51 |
| `up` | 0x52 | `numlock` | 0x53 |
| `f13`–`f24` | 0x68–0x73 | `menu` | 0x65 |

These are the standard boot-keyboard usages (USB HID Usage Tables, page 0x07). Shifted glyphs
reuse the base letter/number usage plus the Shift bit: `A` = {0x02, 0x04}, `!` = {0x02, 0x1e}.

## 5. The clock: absolute deadlines

One key event per tick, paced on a running absolute deadline so the error never accumulates.

```c
static void ts_add_ns(struct timespec *t, long ns) {
    t->tv_nsec += ns;
    while (t->tv_nsec >= 1000000000L) { t->tv_nsec -= 1000000000L; t->tv_sec++; }
}

static void wait_tick(Output *o) {
    if (!o->started) { clock_gettime(CLOCK_MONOTONIC, &o->next); o->started = true; return; }  // first event: immediate
    ts_add_ns(&o->next, o->tick_ns);
    int rc;
    do { rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &o->next, NULL); } while (rc == EINTR);
    // catch-up: if we are far behind (suspend/resume, SIGSTOP), resnap instead of bursting
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    if (ts_diff_ns(&now, &o->next) > 50 * o->tick_ns) o->next = now;
}
```

Why this shape, with evidence:

| Choice | Reason | Source |
|---|---|---|
| `next = next + tick`, not `now + tick` | relative sleeps accumulate the wake-up latency on every event (a 20 ms tick becomes 20.1 ms, 1000 events drift 100 ms). Absolute deadlines make the error non-cumulative. | cyclictest `cyclictest.c:736-739`, `:895-902`; man `clock_nanosleep(2)`: "Using an absolute timer is useful for preventing timer drift problems" |
| `TIMER_ABSTIME` + `rem = NULL` + loop on `EINTR` | with an absolute deadline the kernel does not fill `rem` and the call "can be restarted using the same t argument"; `clock_nanosleep` is never auto-restarted by `SA_RESTART`. musl writes `rem` only for relative sleeps (`musl/src/time/clock_nanosleep.c:35`). | man page §1; cyclictest `:777-784` treats `EINTR` as the only benign error |
| `CLOCK_MONOTONIC` | immune to `settimeofday`/NTP jumps that would fire a `CLOCK_REALTIME` deadline early or late. Does not advance during suspend, hence the catch-up rule. | man page §3 |
| Deadline in the past returns immediately | makes the catch-up logic cheap: no negative-sleep handling. | man page §2 |
| Catch-up threshold 50 ticks (1 s) | after a laptop resume we resnap once rather than burst 50 key events. | cyclictest `:904-905` |

Precision: Linux `clock_nanosleep` wakes within tens of microseconds on an idle box, up to a
few ms under load; at a 20 ms tick that is invisible, and it is far faster than a USB host's
1–8 ms polling interval anyway.

## 6. `sleep ms`, `delay ms` and `keydelay ms`

```c
void out_sleep_ms(Output *o, int64_t ms);               // one-shot pause (the `sleep` statement)
void out_set_default_delay(Output *o, int64_t ms);      // the `delay` statement: store in o->default_delay
void out_set_tick(Output *o, int64_t ms);               // the `keydelay` statement: set o->tick_ns (the in-script -d)
void out_action_gap(Output *o);                         // the evaluator calls this once per output statement (03 §4.1);
                                                        // sleeps default_delay before every action but the first
```

`keydelay` and `-d` write the same `tick_ns`: `-d` sets it once at `out_open`, `keydelay` changes it
mid-run. `wait_tick` reads it per key event, so the new value takes effect from the next key; changing
it never disturbs the running deadline (05 §5).

### 6.1 Reading the settings back

The four settings (`delay`, `keydelay`, `fastmode`, `ultramode`) are also readable: the bare keyword
in expression position evaluates to the current value (02 §4.2, `E_SETTING`). This is what lets a
function snapshot and restore the caller's state instead of hardcoding the defaults.

```c
int64_t out_delay_ms(const Output *o);   // o->default_delay
int64_t out_tick_ms(const Output *o);    // o->tick_ns / 1000000, back to ms
int64_t out_fast(const Output *o);       // 0 or 1
int64_t out_ultra(const Output *o);      // 0 or 1
```

A fifth read is different in kind: `capslock_on` / `numlock_on` / `scrolllock_on` return the host's
live lock-key LEDs, not a stored setting, so the getter is fallible and `bool`:

```c
Status out_led(Output *o, int bit, bool *val, const char **err);  // bit 0 Num, 1 Caps, 2 Scroll
```

The host sends a one-byte HID **output** report (the mirror of the 8-byte input reports we write)
whenever a lock LED changes. To read it we open the node `O_RDWR` (§1.1) instead of write-only, the
one place anything reads the device; typing stays blocking and untouched. `out_led` drains every
queued report with a zero-timeout `poll`, keeping the last byte as `o->led_state` (so a read returns
the current state even between changes), then returns the requested bit. It fails, as a runtime
error at the reading expression, when there is no host to answer: `OUT_TRANSCRIPT` mode (a dry run
cannot be dry-run, by design) or a node that would only open write-only. The parser reuses the
`E_SETTING` keyword-reads-itself machinery (02 §4.2); only the evaluator branch is new, because this
is the first read that is `bool` and can fail.

A sixth read, `host_os`, builds on the LED reads to name the host OS as a string:

```c
Status out_detect_os(Output *o, const char **name, const char **err);  // "windows"/"linux"/"macos"/"unknown"
```

It probes by toggling a lock key (a bare press/release report via `tap_key`, no `wait_tick`) and
asking whether the host **echoes any LED report** for it, which is exactly whether the host reflects
that key: NumLock not reflected -> macOS (it ignores NumLock on an external keyboard); ScrollLock
reflected -> Windows, else Linux; no CapsLock echo at all -> `"unknown"`. The signal is report
*arrival*, not a bit value: `key_is_reflected` first `drain_led`s the queue so only this toggle's
echo can arrive, then `wait_led_report` blocks in `poll` until a report comes or the timeout. Keying
off arrival rather than comparing the LED bitmap to a remembered value is deliberate: on a fresh
process the cached state is unknown, and a lock key that starts *on* toggles *off* to the same bit
value we would have assumed, so a bit-compare misses it (an early bug). `wait_led_report` is also
the speed difference from the `.qk` version: it returns on the host's real latency (tens of ms)
instead of a fixed `sleep`. Only the no-echo branches (macOS NumLock, Linux ScrollLock) have to
wait, since you cannot conclude "no echo" without waiting, and that wait is **calibrated**: the
CapsLock connectivity probe always echoes, so we time it and set the no-echo timeout to
`OS_ECHO_MULT` (5x) that latency, floored at `OS_ECHO_MIN_MS` (120 ms) and capped at
`OS_PROBE_TIMEOUT_MS` (600 ms, also the timeout for that first uncalibrated caps probe). A reflected
key answers about as fast as Caps did, so 5x its latency is a confident "nothing is coming" --
typically ~150-250 ms rather than a fixed 600. A
definite result is cached in `o->os_name`, so a second read neither re-toggles the keys nor
re-probes; `"unknown"` is not cached, so a read after the host comes up retries. It fails in a dry
run like the LED reads. The evaluator wraps the returned static string with `qstr_dup` (value.c)
into a `VAL_STR`.

**Deferred on purpose:** blocking `wait_for_*` statements (polling with `sleep` covers the need).
`host_os` supersedes the earlier plan to keep OS detection script-only; the `.qk`
`examples/os-detect.qk` stays as a worked example of the lock-key reads underneath it.

Two decisions worth keeping. **Symmetric keyword, not a namespace.** We set with `keydelay N` and
read with bare `keydelay`, one word both ways. A `quacky.keydelay`-style member syntax was rejected:
the language has no objects or `.` anywhere, so introducing member access for four read-only values
is machinery the problem does not need, and it would be asymmetric with the setter. **Read as int.**
All four return an int (the modes as 0/1), matching how they are written (`fastmode 1`), so a value
round-trips straight back into the setter with no new `bool` path and no change to `eval_count`.
`tick_ns` is only ever set as `ms * 1000000`, so `out_tick_ms` divides back exactly. `sleep` is a
one-shot action with no stored value, so it is not readable.

`out_sleep_ms` shares the clock so the script's `sleep` and the key cadence agree:

```c
void out_sleep_ms(Output *o, int64_t ms) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    ts_add_ns(&t, ms * 1000000L);                 // ms validated ≥ 0 by the evaluator; capped (§8) so the ns math stays in range
    int rc; do { rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL); } while (rc == EINTR);
    o->next = t;                                   // the next key event is due right after the pause, not a tick later
}
```

In a dry run (transcript mode) each pause also prints a best-effort marker, `[sleep Nms]` from
`out_sleep_ms` and `[delay Nms]` from `out_action_gap`, so a rehearsal shows its timing without a
device. The pause still happens in real time, so wall-clock timing tests keep working; `--hid`
mode prints nothing extra.

`delay` and `sleep` are additive and predictable: `delay` inserts a gap between output actions via
`out_action_gap` (never before the first or after the last, never on non-action statements), and
`sleep` fires where it is written and stacks on top of that gap. `repeat` (01 §6.5) is handled in
the evaluator (03) by re-running the previous action node, and each re-run takes the gap through
`out_action_gap`, so it needs nothing extra here.

## 7. Signals and failure

| Event | Policy |
|---|---|
| `SIGPIPE` (a transcript reader went away) | `signal(SIGPIPE, SIG_IGN)` at startup; `write` returns `EPIPE`, which becomes the runtime error "output error: Broken pipe" and exit 1. |
| write to `/dev/hidgX` fails (`ESHUTDOWN`, `EIO`: host unplugged, gadget not bound) | runtime error with `strerror`, exit 1. Quacky never tries to re-compose the gadget; that is USB Arsenal's job. |
| `SIGINT` / `SIGTERM` during a pause | default action, process dies. Nothing is buffered; writes already landed. No handlers installed. On HID this can leave a key reported as held; a cautious script ends with `release all`. |
| `ENOSPC` on a transcript file | runtime error with `strerror`, exit 1. |
| `fsync` | not called. The guarantee is "bytes reached the kernel in order", not "on disk". Documented in the README. |

## 8. Tick knob

`-d MS` (default 5) sets the per-event tick. `-d 0` disables the sleep entirely (`wait_tick`
returns early), which is what the golden-file tests use so a long expected output does not take
tens of seconds. Internally `tick_ns = MS * 1000000L`; `long` is 32-bit on i686/armhf, so cap
`MS` (and any `sleep`/`delay` argument) at 2 000 000 (≈33 min) at option/eval time to keep the
nanosecond multiplication in range.

## 9. Size of this module

About 200 lines of C in `output.c` plus the two static tables in `keys.c`. It is the one place
the language touches the OS besides reading the script, so it is also the one place the test
suite (08) exercises with a stopwatch and with a byte-for-byte capture of the HID reports.
