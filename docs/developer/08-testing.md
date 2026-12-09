# 08 · Testing

Three layers, all driven by one shell script so there is no test framework dependency.

## 1. Golden-file tests (correctness)

```
tests/
  cases/
    arith.qk          arith.out
    strings.qk        strings.out
    control.qk        control.out
    funcs.qk          funcs.out
    type_escapes.qk   type_escapes.out
    keys.qk           keys.out    keys.hid     (transcript + captured HID report bytes)
    errors/
      undef_var.qk    undef_var.err   (expected stderr, exit code in first line)
      div_zero.qk     ...
  run.sh
```

`run.sh`: for every `cases/*.qk`, run `quacky -d 0 -o $tmp case.qk`, `cmp $tmp case.out`
(transcript backend). For a `case` that also has a `case.hid`, run
`quacky -d 0 --hid $tmp_dev case.qk` where `$tmp_dev` is a **regular file** (the HID backend
`write(2)`s the same bytes to any fd), then `cmp $tmp_dev case.hid` to check the exact report
stream. A `case.de.hid` is the same check run with `--layout DE`. For `errors/*.qk`, compare stderr and exit code. `-d 0` disables the tick so a long
expected file finishes instantly.

Required coverage (one case each, mapped to the spec):

| Case | Checks |
|---|---|
| `arith` | every row of spec §4.2: wrap, `INT64_MIN / -1`, `% -1`, shift ≥ 64, negative shift, arithmetic `>>` |
| `precedence` | `1 + 2 * 3`, `a & b == 0` behaves as C, `!true \|\| true`, grouping |
| `strings` | concat with int and bool, `<` ordering, equality across types is `false` |
| `control` | `if/elif/else`, nested `while`, `break`/`continue`, `for` inclusive and empty range |
| `funcs` | forward call (hoisting), recursion (`fib 20`), arity error, no-value error, global write from function, const write error |
| `type_escapes` | `\n \t \\ \$ \xHH \0NNN \c`, `$var`, `${expr}`, lone `$`, `#` inside line, empty `type`, UTF-8 string with multi-byte characters |
| `comments` | `#` line, `#[ ]#` block across lines, `#` inside string literal kept |
| `import` | `import` of a module (functions + a `const`), a nested import relative to the importing file, and import-once dedup of a file reached by two spellings (a second splice would be a duplicate-function error). Modules live in `cases/imports/` so the `cases/*.qk` glob does not run them standalone. A second, runtime-generated check (absolute paths are not portable in a committed case) proves the dedup is by file identity (`stat` dev+ino), not path text: a module imported once relatively and once absolutely is still one file |
| `pacing` | a `delay` gap and an explicit `sleep` show as `[delay Nms]` / `[sleep Nms]` markers in the transcript, the gap falls between actions (not before the first), and the two stack additively |
| `keys` | chords (`ctrl + c`, `ctrl + alt + delete`, lone `enter`), shifted chord target (`shift + a`), a punctuation key in a chord (`ctrl + =`, `ctrl + +`, where the symbol lexes as an operator token, not an ident), `hold`/`release` with the held set merged into later reports, `release all`, `delay` pacing, `repeat` of the previous action, `type` characters that need Shift. Checked in **both** backends: transcript tags in `keys.out`, exact bytes in `keys.hid` |
| `layout_de` | `--layout DE` bytes (`layout_de.de.hid`): every character the German table moves or adds (Y/Z swap, umlauts, ß, the shifted number row, the AltGr symbols, the ISO key), the keys it shares with US, and chords that resolve through it (`ctrl + z`, `ctrl + -`, `ctrl + /` with its merged Shift). The runner also checks that an unmappable DE character (`^`) errors with the layout's name and types nothing, and that an unknown `--layout` is a usage error |
| `errors/*` | one file per catalogue entry in 06 §5, plus syntax errors: `break` outside loop, unterminated string, unclosed `#[`, unbalanced `${`, `unknown key`, `too many keys in a chord`; and keystroke runtime errors: unmappable `type` char under `--hid`, `release` of an unheld key, `repeat` with no action, a missing `import` target |

`--check` is covered for free: each `errors/*` syntax case is also run as
`quacky --check case.qk` and must print the same diagnostic and exit 2 while producing **no**
output to `$tmp`, and each good `cases/*` must `--check` clean with exit 0.

Mode equivalence: the runner also checks that the `fastmode 1` / `ultramode 1` statements produce
HID bytes identical to the `--fast` / `--ultra` flags, and that `fastmode 0` matches no flag, by
running a statement script and a flag run over `--hid` to temp files and comparing with `cmp`.

## 2. Timing test (the feature)

```sh
start=$(date +%s%N)
quacky -d 20 -o /dev/null tests/timing_100chars.qk    # script types exactly 100 characters + newline
elapsed_ms=$(( ($(date +%s%N) - start) / 1000000 ))
# 100 chars → 99 gaps (first char is immediate) + 1 newline gap = 100 ticks = 2000 ms
[ $elapsed_ms -ge 1990 ] && [ $elapsed_ms -le 2150 ]
```

Tolerance: lower bound tight (we must never be fast), upper bound +150 ms for scheduler noise
on a loaded CI box. Run on the **native** build only; under qemu-user timing is meaningless.

Second timing case: `sleep 500` then `type x` must land `x` at 500 ms ± 20, not 520 (05 §5).

Drift test: 500 characters at `-d 10` must finish within 5 000 ms + 60 ms. A relative-sleep
implementation accumulates ~50–100 µs per character and fails this; the absolute-deadline one
passes with margin.

`delay` cases (all at `-d 0`, so only the `delay` statement contributes): a `delay 200` script of
pure assignments plus one type finishes in a few ms (the gap never pauses non-actions); `delay 200`
between three typed lines is two gaps (~400 ms, none before the first or after the last); and
`delay 200` with a `sleep 100` between two actions is ~300 ms, proving the two stack rather than
override. A `keydelay` case types 10 characters at `keydelay 40` (with `-d 0`) and must land at
~400 ms (10 gaps), showing the per-key tick is settable from inside the script.

## 3. Cross-architecture runs

`qemu-user-static` is **not installed** on this machine (checked). Install on Fedora:

```sh
sudo dnf install qemu-user-static        # registers binfmt_misc, so bin/quacky-aarch64-linux-musl runs directly
```

Then `run.sh` loops over all five binaries for the golden tests (not the timing tests). The
static musl binaries need no sysroot, which is the whole point of `-static`. Priority: i686 and
armhf, because they are the 32-bit targets where `long`/`size_t` bugs surface.

## 4. Sanitizers and fuzzing

- `make debug-hardened` (07 §2) builds with ASan + UBSan, with recovery off so any UB fails the run; the golden suite runs under it. UBSan is the proof that `int_op` has no signed overflow.
- Cheap fuzzing without tooling: a 30-line script that mutates `tests/cases/*.qk` bytes randomly and asserts the interpreter exits 0, 1 or 2 and never crashes (exit ≥ 128). Run with `-d 0` and a `timeout 2` wrapper (a mutated `while true` loop is expected and fine).
- `afl++`/`libFuzzer` are upgrades; the entry point is `parse(const char *src, size_t len)`, which is already a pure function.

## 5. What is deliberately not tested
- Behaviour when the output file disappears mid-run (`O_APPEND` to an unlinked inode keeps working; no spec).
- Timing under `qemu`.
- Memory leaks beyond what ASan reports on the golden suite; the arena is freed at exit and refcounts are exercised by `strings.qk` loops.
