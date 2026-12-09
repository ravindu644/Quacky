<img src="docs/assets/hero.png" alt="Quacky: write a keystroke injection script, your phone becomes a USB keyboard, and types it on the computer" width="100%">

[![Latest release](https://img.shields.io/github/v/release/ravindu644/Quacky?label=Release&style=for-the-badge)](https://github.com/ravindu644/Quacky/releases/latest)
[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg?style=for-the-badge)](./LICENSE)

# Quacky

Quacky is a tiny scripting language and the interpreter that runs it. You write what to type and
which keys to press; a phone plugged into a computer types it as a USB keyboard. It is a free and
open-source replacement for commercial keystroke injection tools, built for educational and
experimental purposes only. A dry run shows every keystroke first, and a script with a syntax
error types nothing at all.

- **Rehearse before anything types.** A dry run prints what the keyboard would do, and `--check`
  finds a syntax error without pressing a key.
- **A small, real language.** Integers, booleans and strings, `if`, `while` and `for`, functions,
  `import`, `$name` inside typed text, and `type_file` to type a whole file.
- **Keys, not only text.** Chords like `ctrl + alt + delete`, keys held across lines, pacing to the
  millisecond, and `--layout DE` for a German host.
- **Reads the host back.** Its lock-key LEDs and `host_os` let a script branch on the machine it
  is typing into, and `echo` and `exit` report and stop.
- **Runs on the phone you have.** [USB Arsenal](https://github.com/ravindu644/USB-Arsenal) makes a
  rooted Android phone the keyboard. Quacky is one static binary of 89 to 129 KB for five
  architectures, and about 4,400 lines of C you can read end to end.

## Get started

1. You need a rooted Android phone with [USB Arsenal](https://github.com/ravindu644/USB-Arsenal),
   which ships Quacky. Turn HID on from its Home screen and plug the phone into the computer.
2. Open **Quacky** in the app and write a script, or start from one of the
   [examples](docs/examples.md).
3. Tap **Dry run** to see what would be typed, then **Run** to type it.

From a root shell instead, flash the module from the
[latest release](https://github.com/ravindu644/Quacky/releases/latest), which puts `quacky` on the
`PATH`. To build it yourself, or to dry-run scripts on a Linux computer, see
[Getting started](docs/getting-started.md).

## A script

```
delay 50                 # from here on, pause 50 ms between actions
super + r                # a chord: keys joined with + are pressed together
sleep 400
typeln notepad           # typeln types the line and presses Enter, launching it
sleep 600
typeln Hello from Quacky!
```

## Speed

<p align="center">
  <img alt="Quacky speed lab: 434,906 net WPM in the best case from a Galaxy A16 5G at a 125 us USB poll; each poll interval against its ceiling; how plain, --fast and --ultra fill a keyboard report; real-text speeds; pacing within 0.8 ms" src="docs/assets/poster-light.webp" width="900">
</p>

Typed over USB HID from a Galaxy A16 5G into a Linux text console, every run complete and correct.
The method, every number and how to run it yourself are in
[`tools/README.md`](tools/README.md#the-speed-lab).

> [!WARNING]
> Quacky types into whatever computer the phone is plugged into, at full speed, and there is no
> undo. Use it only on machines you own or are authorized to test, and dry-run every script first.

## Documentation

| Page | What it covers |
|------|----------------|
| [Getting started](docs/getting-started.md) | Building, run modes, and the command-line and exit-code reference. |
| [The language](docs/language.md) | Every feature, with a runnable example for each. |
| [Keys and chords](docs/keys.md) | Modifiers, named keys, chords, holding keys and keyboard layouts. |
| [Examples](docs/examples.md) | Worked scripts, from a one-liner to a complete routine. |

How the interpreter is built, module by module, is in the [developer docs](docs/developer/).

## License

[GNU General Public License v3.0](./LICENSE). Copyright (C) 2026 [ravindu644](https://github.com/ravindu644).
