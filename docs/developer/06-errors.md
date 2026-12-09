# 06 · Errors

## 1. Two classes

| Class | Detected by | Examples | Exit |
|---|---|---|---|
| **Syntax** | lexer/parser, before anything runs | unterminated string, `break` outside loop, `func` inside `if`, duplicate `func`, unbalanced `${`, unknown key name, too many keys in a chord, a **literal** `type_file` path that is missing or not text | 2 |
| **Runtime** | evaluator / output | undefined variable, type mismatch, `/ 0`, const reassignment, arity, recursion depth, unmappable `type` character, `release` of an unheld key, `repeat` with no action, a **computed** `type_file` path that is missing or not text, output/`EPIPE` | 1 |
| Usage | `main` | unknown flag, unreadable script, cannot open `-o` file, `--hid` node will not open | 64 (`EX_USAGE`), 66 (`EX_NOINPUT`), 73 (`EX_CANTCREAT`), 74 (`EX_IOERR`) from `<sysexits.h>` |

Exit 0 means the whole program ran. A syntax error therefore guarantees **no output was
produced**, which matters for a tool whose output is append-only.

`type_file` is read and validated at the phase that can know its path: a **literal** path is checked
at parse time (so `--check` catches a bad file and it joins the syntax class), a **computed** path
only at run time. The one non-fatal diagnostic is a `warning:` the parser prints under `--check`
when it meets a computed `type_file` path it cannot check statically; it does not change the exit
code.

## 2. Message format

```
greet.qk:12:9: error: operator '+' expects int and int, got str and bool
  total = name + flag
               ^
```

`file:line:col: error: message`, then the offending source line, then a caret under the
column. This is chibicc's `verror_at` (`tokenize.c:28-50`): find the line containing `loc` by
walking back to the previous `\n`, print it, print `col` spaces and `^`. Since tokens are
slices into the source buffer (02 §2), `loc` is just `tok.start`. chibicc computes the display
width for the caret so tabs and wide characters line up; replace tabs with a single space when
printing the line and the simple column count is correct.

Runtime errors use the `line`/`col` stored on the AST node that failed (every `Expr`/`Stmt`
carries them, 02 §5). clox prints only `[line N] in script` (`vm.c:46-64`); the caret line is
worth the extra 15 lines of code.

## 3. Propagation: status codes, not longjmp

Decision: **status codes** (03 §1).

| | Status codes (picol) | `setjmp`/`longjmp` (Lua) |
|---|---|---|
| `return`/`break`/`continue` | same mechanism, free | still need their own path |
| Cleanup between throw and catch | normal C control flow: every `str_release` runs | must be done by the catcher, or leaked; Lua keeps all live values on its own stack so it has nothing to clean on the C stack |
| Pitfalls | one `if (s != ST_OK) return s;` per call site; forgettable but greppable | locals modified after `setjmp` must be `volatile`; `jmp_buf` must live in a frame that is still active; Lua chains them: `lua_longjmp.previous`, `ldo.c:61-65`, `LUAI_TRY/THROW`, `:97-105`, `luaD_rawrunprotected`, `:162-166` |
| Cost | one compare per node | one `setjmp` per protected call |

For a refcounted-string tree-walker the cleanup argument decides it. If the interpreter ever
grows a GC that tracks every live value (as Lua's does), `longjmp` becomes viable and the
Lua files above are the template.

## 4. Raising

```c
Status rt_error(Interp *I, int line, int col, const char *fmt, ...);   // formats into I->err, records line/col, returns ST_ERR
```

It takes the failing node's `line`/`col` directly rather than a `const Node *at`: `Expr` and
`Stmt` are distinct types with no shared node, so the two ints are simpler and UB-free. Call
sites read `return rt_error(I, e->line, e->col, "undefined variable '%.*s'", (int)name.len, name.p);`.
`main` prints via the same `print_diagnostic(file, src, line, col, msg)` the parser uses, so
both classes look identical to the user.

The parser raises with `syntax_error(P, tok, fmt, ...)` which prints immediately and
`exit(2)`: there is no error recovery or multi-error reporting. First error wins. (clox's
panic-mode synchronisation is an upgrade, not a need.)

## 5. Message catalogue (so wording is consistent)

| Condition | Text |
|---|---|
| unknown identifier | `undefined variable 'x'` |
| const write | `cannot assign to constant 'X'` |
| redeclared const | `constant 'X' already declared` |
| type mismatch | `operator '<op>' expects <t> and <t>, got <t> and <t>` |
| condition not bool | `condition must be bool, got int` |
| div/mod zero | `division by zero` |
| sleep negative | `sleep expects a non-negative int` |
| delay negative | `delay expects a non-negative int` |
| repeat negative | `repeat expects a non-negative int` |
| arity | `function 'f' expects 2 arguments, got 3` |
| no value | `function 'f' returned no value` |
| unknown function | `undefined function 'f'` |
| depth | `recursion too deep (limit 200)` |
| unmappable char (HID only) | `no US-layout key for U+XXXX` (`DE` under `--layout DE`) |
| release unheld key | `release of key that is not held: 'X'` |
| repeat no action | `repeat with no preceding action` |
| output | `output error: <strerror>` |
| type_file open | `cannot open "<path>": <strerror>` |
| type_file not text | `file "<path>" is not valid UTF-8 text` |
| type_file too large | `file "<path>" is too large` |
| computed path not str | `type_file path must be a string, got <t>` |

The `type_file` file messages are raised at parse time for a literal path (exit 2) and at run time
for a computed one (exit 1), through the same `textfile.c` loader.

Syntax-class keystroke messages (raised before any output): `unknown key 'X'`,
`too many keys in a chord (max 6)`.

Type names in messages: `int`, `bool`, `str`.
