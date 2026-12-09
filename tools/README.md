# tools

Small companions to the interpreter. Not part of the `quacky` build (`src/*.c`), so they do not
ship in the static binaries.

## qtype

A raw-terminal typing-speed meter: the console answer to a browser typing test. A browser page
re-renders on every keystroke, so it measures the browser, not the keyboard. `qtype` puts the
terminal in raw mode and just drains stdin as fast as the kernel delivers it, timing the first
byte to the last, with no echo during capture. That makes it a fair stopwatch for a USB HID
gadget typing at full tilt.

```sh
cc -O2 -Wall -Wextra -o tools/qtype tools/qtype.c   # quick host build
./tools/qtype passage.txt       # interactive: dim hint, your typing overlaid, live stats
./tools/qtype --bench passage.txt   # no echo, no drawing: the raw ceiling
```

`make qtype` cross-builds a static `qtype` for every architecture and packages them as
`output/qtype-v<version>.tar.gz`, so the meter can run on whichever machine is receiving the
keystrokes.

Two modes. The default is an interactive view, like MonkeyType: the passage shows as a dim hint,
typed characters overlay it (correct in normal weight, wrong in red on the expected glyph), a
caret marks the position, and a header shows live wpm / accuracy / elapsed / progress. Because it
redraws each frame, its number includes the cost of drawing, so use `--bench` for the fair
ceiling: that mode captures with no echo and no rendering, timing only how fast the bytes arrive.

Either way it waits for input, and when typing stops (the passage is complete, or input idles)
it prints characters read, accuracy against the target, elapsed time, chars/sec, and net/raw WPM.
Feed the same text to Quacky (`type <the passage>\c` on one line) over `--hid`, focus the
terminal, and read the number.

## The speed lab

`tools/lab/` measures how fast Quacky types over USB HID, and draws the poster in the README from
what it measured. A phone types each text into `qtype --bench` on a text console of the host
computer, with no desktop or terminal emulator in between, so the time is spent moving keystrokes.
Every run is checked character by character; all 120 runs in `results.csv` arrived complete and
correct.

The host collects one keyboard report per USB poll, and a report holds at most six keys. That sets
a ceiling of 6 keys per poll, or 576,000 net WPM at the shortest poll of 125 us. The modes fill a
report differently: plain typing sends a press and a release per key, `--fast` lets the next key go
down as the last comes up, and `--ultra` packs up to six different keys that share a Shift state.

Galaxy A16 5G (MediaTek, USB 2.0 high-speed) into a Fedora laptop, all at `-d 0`, median net WPM
of three runs:

| Poll | plain | `--fast` | `--ultra` | `--ultra`, best case | Best case against the ceiling |
|---|---|---|---|---|---|
| 125 us | 36,570 | 72,104 | 179,084 | 434,906 | 76% of 576,000 |
| 250 us | 21,286 | 39,922 | 97,707 | 245,661 | 85% of 288,000 |
| 500 us | 11,652 | 22,896 | 54,297 | 137,952 | 96% of 144,000 |
| 1 ms | 5,972 | 11,694 | 27,883 | 71,471 | 99% of 72,000 |

The first three columns type `real.txt`, a 1,790-character English paragraph. The best case types
`best.txt`, which repeats `abcdefghijklmnopqrstuvwxyz0123456789 -=;',./`: no key repeats within a
report and none needs Shift, so `--ultra` fills all six slots. Real text keeps breaking the pack on
repeated letters and capitals, which is why it gets about 2.3 keys per poll instead of 6.

With a delay, the clock holds: over the 131 gaps of `pace.txt`, the worst miss against the
predicted time is 0.8 ms at `-d 5` (2,398 WPM, the default), 0.5 ms at `-d 20`, 0.3 ms at `-d 50`
and 0.6 ms at `-d 100`.

The phone sets the last stretch at 125 us. A Galaxy S10 5G (Exynos 9820) reached 464,789 WPM on
the best case as its median and 500,625 at best, with a wider spread; its runs are in
`results.csv` under `s10`. A OnePlus 11, measured separately on a text console with the same 44
keys, passed 550,000 WPM.

### Running it

1. Build the phone binary with `make all-build` (the lab pushes `output/quacky-aarch64`; set
   `QUACKY` for another), and connect the phone with `adb`. It needs USB Arsenal running HID, on a
   kernel with its f_hid interval patch.
2. Run `tools/lab/lab.sh`. It builds `qtype`, pushes Quacky and the texts, and prints an `openvt`
   command; run that as root. The host switches to the lab's console (tty8) and the runs start.
3. When the console asks for another interval, set it in USB Arsenal. Before each batch the lab
   reads the host's own copy of the descriptor (`lsusb -v`, `bInterval`) and skips an interval the
   host is not really polling at. USB Arsenal's 1 ms setting writes `0` (the kernel's default),
   which keeps the last value written until a reboot; for a real 1 ms, write it explicitly with
   `usb-arsenal setup set hid_interval=4 && usb-arsenal hid apply`.
4. The results land in `tools/lab/results.csv`, and `tools/lab/render.sh` redraws the poster into
   `docs/assets/`. `PHONE=s10 tools/lab/lab.sh 1 2` labels another phone's runs and picks the
   batches (`1` to `4` for 125 us to 1 ms, `pace` for the delays).
