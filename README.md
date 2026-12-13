# Myna

**Myna is an interpreted language with AI-agent calls built into the language itself.**
You declare the agents you want to use with `agent` at the top of the file, then call them from ordinary code with `ask` and a prompt block (`/* */`). The result comes straight back as a value of the type you specified (number, string, list, or map), ready to use.

It is a bytecode interpreter in a single C file (`myna.c`, about 3,000 lines) and builds with nothing but a C compiler, with no external libraries. Ordinary code runs 1.5 to 2 times faster than Python.

```myna
agent claude                              # the first agent declared is the default
agent coder = codex

let sum = ask(claude) -> int /*
  What is the sum of the multiples of 3 from 1 to 100?
*/
print(sum + 1)                             # a real integer, so you can compute with it right away

let review = "Shipping was slow, but the quality is the best"
if ask(coder) -> ["positive", "negative", "neutral"] /* What is the sentiment of this review? ${review} */ == "positive" { print("Good review") }
```

## Build and run

```sh
cc -O2 -o myna myna.c -lm
./myna examples/demo.myn
./myna examples/sample.myn term1   # a sample that exercises most of the syntax (runs with a mock agent)
./myna -d examples/demo.myn          # show the compiled bytecode
./myna --gc-stress examples/demo.myn # run the GC every time an object is created (for verification)
./myna --version                     # show the version
./myna --manual-gc examples/demo.myn # do not run the GC automatically, only when gc() is called
./myna script.myn a b 3              # everything after the script name is an argument to the script: args()
./myna --log run.log script.myn      # set the log file (default: script.log)
```

## Input, logging, and pausing

```myna
let argv = args()                 # the arguments given at launch. ./myna a.myn a 3  →  ["a", "3"]
let name = input("Name: ")        # read one line while running (always a string)
let age = int(input("Age: "))     # input is a string, so convert it to use it as a number
log("start", name, age)           # write one line to the log file only, not to the screen
sleep(1.5)                        # pause for 1.5 seconds
```

- `args()` returns the arguments written after the script name as a list of strings. Myna's own options, such as `-d` and `--log`, go before the script name.
- `input()` always returns one line as a string. At end of input it returns the empty string `""`. You can show a prompt first, as in `input("prompt text")`.
- `log(value, ...)` writes one line to the log file only, without printing it to the screen.
- `sleep(seconds)` pauses for that long. Fractions are allowed.

### Log file

Everything that passes across the screen during a run is also written to the log file as is. The date and time appear only on the start and end lines.

```
# report_card.myn

(2026-01-02 03:04:05 start)

== Term 1 report card ==
Name: Minji
start Minji
[ask] helper: Look at the following report card and give one line of encouragement. …
[answer] helper: Everyone did well!
Runtime error: ...
  [line 12] <script>

(2026-01-02 03:04:12 end)
```

| What is recorded | How it appears in the log |
|---|---|
| `print()` output | Same as on screen |
| `input()` | As on screen, the entered text right after the prompt: `Name: Minji` |
| Compile errors, runtime errors | Same as on screen (including the call trace) |
| `log(value, ...)` | The values on one line. Not shown on screen, recorded in the log only |
| Prompt sent to an agent | `[ask] agent-name: prompt` — only the first 100 characters, followed by `…` if longer (newlines become spaces) |
| Result returned by an agent | `[answer] agent-name: result` (in full) |
| `async ask` | The same two lines with a serial number, since the lines of different asks interleave: `[ask #3] agent-name: prompt` when it starts, `[answer #3] agent-name: result` when it is waited for |

- Each run starts with `# script-file-name` and `(yyyy-mm-dd hh:mm:ss start)` and ends with `(yyyy-mm-dd hh:mm:ss end)`, with blank lines in between. The end line is written even when the run ends with an error.
- You set the log file with `--log path` at launch. If you do not, it is the script name with `.myn` replaced by `.log` (`a.myn` → `a.log`).
- The file is not cleared on each run; new output is appended to the end.
- If the log file cannot be opened, Myna reports it once and keeps running without logging (calling `log()` directly is then a runtime error).

## AI agents

### Declaration

Agents are declared at the top of the file, before any other statement. **The first agent declared is the default agent.**

```myna
agent claude                                                  # when the name and the kind are the same
agent reviewer = claude {model: "sonnet", tools: ["Read", "Grep"], dir: "."}
agent coder = codex {model: "<model name>"}
agent gem = gemini
agent mine = cli {cmd: "my-agent", args: ["--quiet"]}
```

Every agent is called by **running a command-line program (CLI)**. Myna does not handle API keys; each CLI takes care of its own login.

| Kind | Command it runs | How the result is received |
|---|---|---|
| `claude` | [Claude Code](https://claude.com/claude-code): `claude -p --output-format json ... -- prompt` | JSON output; the type is passed with `--json-schema` |
| `codex` | Codex CLI: `codex exec --skip-git-repo-check -- prompt` | Standard output |
| `gemini` | Gemini CLI: `gemini -p prompt` | Standard output |
| `cli` | Any other program: `cmd [args...] prompt` | Standard output |

Option values are written as literals (a string, `true`/`false`, or a list of strings).

- Common: `cmd` (the executable; required for `cli`), `args` (extra command-line arguments), `model`, `system` (system prompt), `dir` (working directory)
- `claude` only: `tools` (allowed tools), `permission`, `bare`

For the kinds that answer on standard output (`codex`, `gemini`, `cli`), specifying a type appends a JSON Schema instruction to the end of the prompt, and the JSON is extracted from the returned text and parsed. `system` is prepended to the prompt. `cli` has no `model` option; pass it directly through `args` instead.

### Calling

You declare with `agent` and call with `ask`. Using `agent` where an expression is expected is a compile error.

```myna
ask(agent_name) -> return_type /*
  prompt text
  prompt text
*/
```

- `ask()` with no name uses the default agent. The parentheses cannot be omitted.
- If you omit `-> type`, the answer comes back as a string. Types use the same notation as on variables: `int number string bool`, `[T]`, `{key: T}`, `["a", "b"]`, `T?`. The type is converted to JSON Schema and passed along, and the returned value is checked against the type once more.
- What is inside `/* */` is not a comment but the text sent to the agent. It can span multiple lines; leading and trailing blank lines and the common indentation are stripped.
- `${expr}` inserts the value of the expression at that spot (lists and maps as JSON).
- Write a literal `${` as `\$`, and a `*/` that does not close the block as `\*/`.
- A call is an expression, so it can be used anywhere: in `let`, `if`, `return`, or a function argument.
- It runs without going through a shell, so the prompt is safe no matter what characters it contains.

```myna
fn summarize(text: string) -> {title: string, points: [string]} {
  return ask(reviewer) -> {title: string, points: [string]} /*
    Summarize the following text into at most three key points.

    ${text}
  */
}
```

### Running several agents at once

An agent call can take seconds or minutes. Put `async` in front of `ask` to start the agent and carry on without waiting, so several agents work at the same time.

```myna
let a = async ask(reviewer) -> [string] /* Review file A */
let b = async ask(coder) -> int /* Count the tests */
await(a, b)                      # wait here until both have answered
print(len(a), b + 1)             # a and b are ordinary values from here on
```

- `async ask(...)` returns right away with a pending value. Only the agent processes run at the same time; the script itself still runs one line at a time.
- `await(value, ...)` waits for every pending value among its arguments, including those inside lists and maps.
- Using a pending value where the actual value is needed (arithmetic, comparison, `print`, a built-in function or method, `if`, an index) waits for it on the spot, so a forgotten `await` never gives a wrong result. `await` is the place where you choose to wait for several at once.
- Storing a pending value does not wait: assigning it to a variable, putting it in a list or map, passing it to your own function, and returning it all leave it pending. `xs.push(...)`, `xs.pop()` and `xs.shift()` move it without waiting too; every other built-in function and method waits (`len(xs)` waits only if `xs` itself is pending).
- For a number of asks that is not known in advance, collect the pending values in a list and await the list:

  ```myna
  let answers = []
  for file in files { answers.push(async ask() /* Summarize ${file} */) }
  await(answers)
  ```

- Reusing a variable is a plain assignment: `a = async ask() /* ... */`. If the earlier ask is still running and nothing else refers to it, its agent is stopped when the GC frees it.
- If the agent fails or the answer does not match `-> type`, the runtime error is raised where the value is waited for, with the same message as `ask`.
- A type annotation on a variable or parameter lets a pending value through; the answer is checked against the ask's own `-> type` when it arrives.
- At most 8 agents run at once. A further `async ask` waits until one of them finishes.
- Agents that are still running when the script ends are stopped.
- Two agents changing files in the same folder at the same time can overwrite each other's work. Use `async` for work that only reads, or give each agent its own folder with `dir`.

### Trying it without installing anything

Test with a mock Claude Code (`test/mock_claude.py`) and a mock CLI that answers on standard output (`test/mock_cli.py`).

```sh
./myna examples/agent_test.myn
./myna examples/async_test.myn   # several asks at the same time
```

## Language summary

If you are new, work through the [guide](docs/guide.md) in order. The complete rules are collected in tables in the [grammar reference](docs/grammar.md).

- One statement per line with no semicolons, `{ }` blocks, Korean identifiers
- Calls always take parentheses: `print(value, ...)`, `ask()`, `f(x)`. `print x` or `ask` without parentheses is a compile error.
- `agent`, `ask`, `async`, `let`, `free`, `fn`, `if/else`, `while`, `for x in range/list/map/string`, `break`, `continue`
- Lists and maps do not use the `+` and `-` operators; they are changed only through the methods below. `==` and `!=` compare the contents of lists and maps (key order does not matter for maps).
- Strings are written in double quotes, and `${expr}` inserts the value of the expression at that spot: `"sum: ${x + 1}"`, `"name: ${m["name"]}"`. Write a literal `${` as `\$`.
- Lists `[1, 2]`, maps `{"name": "value"}`, first-class functions without closures
- Map keys are ordinary expressions. Literal text keys take quotes (`{"name": "Minji"}`), and an unquoted name is read as a variable (`{subject: 85}` uses the value of the variable `subject` as the key). Numbers and computed values work too: `{1: "a", "final " + subject: 70}`.
- What goes inside square brackets is also an ordinary expression: `m["name"]`, `m[key_var]`, `xs[0]`, `xs[-1]`, `xs[i]`, `xs[i + 1]`. `m[name]` uses the value of the variable `name` as the key.
- Reading a slot that does not exist gives `nil` for both lists and maps: `xs[99]`, `m["missing_key"]`.
- There is no `m.name` notation. `${ }` is not used in key position (`${ }` is used only inside strings and prompts).
- Optional type annotations: `int number string bool any list map fn`, `[T]`, `{key: T}`, `["a", "b"]`, `T?`. Only the places you annotate are checked at run time. Keys in a type annotation are written as bare names (`{name: string}`), and only keys that cannot be written as a name take quotes (`{"final score": int}`).
- A list of string literals such as `["a", "b"]` is the type "one of these strings". It needs at least two entries, and it is told apart from `[T]` (a list of T) by whether strings appear inside. There is no `"a"|"b"` notation.
- The type names `int number string bool any list map` are reserved words, so they cannot be used as variable or function names.
- Text that matches a reserved word cannot be used as a map key. `{"list": 1}` and `m["free"] = 1` are both errors, and it is also an error when `from_json` or an agent's answer contains such a key.
- Built-in functions: `print len type split input args log sleep await to_json from_json gc`, and more
- List and map methods: called only in the form `target.name(args)` (calling `push(xs, 1)` is an error. `keys` and `values` have been removed)

  | Call | What it does | Returns |
  |---|---|---|
  | `xs.push(value)` | Append to the end | `xs` |
  | `xs.push(list)` | Append the elements to the end | `xs` |
  | `m.push(map)` | Merge the map. For equal keys, the value from the later map wins | `m` |
  | `xs.remove(value)` | Remove every element equal to that value | `xs` |
  | `xs.remove([value, ...])` | Remove all of the values in the list | `xs` |
  | `m.remove(key)` | Delete the key:value pair by key | `m` |
  | `m.remove([key, ...])` | Delete the keys in the list | `m` |
  | `xs.sort()` | Sort by value | `xs` |
  | `m.sort()` | Sort by key | `m` |
  | `m.sort_by_value()` | Sort by value (same as `sort()` on a list) | `m` |
  | `xs.shift()` | Remove from the front (lists only) | The removed value (`nil` if empty) |
  | `xs.pop()` | Remove from the end (lists only) | The removed value (`nil` if empty) |

  - The same name does the same job on lists and maps: `push` adds, `remove` removes, `sort` sorts.
  - The only way to put a single key:value pair into a map is `m["key"] = value`. There is no `m.set` or `m.add`.
  - Everything except `shift` and `pop` returns the target, so calls can be chained: `m.push({"a": 1}).remove("b")`.
  - When `push` or `remove` is given a list, it always handles the elements inside one by one. To treat the list itself as a single element, wrap it once more: `xs.push([[1, 2]])`, `xs.remove([[1, 2]])`.
  - `remove` simply skips missing values, missing keys, and values that cannot be keys (`nil` and so on). In a method argument a key is a value, so write it as a string: `m.remove("name")`.
  - The sort order is booleans < numbers < strings < everything else, and equal values keep their original order. `nil`, lists, maps, and functions gather at the end in their original order.
  - Only these methods can follow a dot. Method names are not reserved words, so they can be used as variable names.
  - Get the list of a map's keys with `list(m)`.
- Type conversion: call the type name like a function (`str`, `num`, and `join` have been removed)

  | Call | Result |
  |---|---|
  | `string(value)` | The value as text. `string(29)` → `"29"` |
  | `string(list, separator)` | The elements joined with the separator. `string(["a", "b"], ", ")` → `"a, b"` |
  | `number(value)` | As a number. `number("3.5")` → `3.5`; a string that cannot be read as a number gives `nil`; `true`/`false` give `1`/`0` |
  | `int(value)` | As an integer, dropping the fractional part. `int("-2.9")` → `-2` |
  | `bool(value)` | Only `nil` and `false` are `false`; everything else is `true` (`0` and `""` are `true` too) |
  | `list(value)` | A list is copied, a string becomes its characters, a map becomes its keys. `list("ab")` → `["a", "b"]` |
  | `map(value)` | A map is copied, a `[[key, value], ...]` list becomes a map. `map([["a", 1]])` → `{"a": 1}` |

  Values of a kind that cannot be converted (`number([1])`, `list(3)`, and so on) are a runtime error. Copies are shallow.

## Freeing variables

Variables are declared with `let`, and a variable you are done with can be released with `free`.

```myna
let lines = ask() -> [string] /* Read the log file */
let count = len(lines)
free lines             # from here on, 'lines' is no longer a variable
gc()                   # when you want the memory back right away
```

- `free` breaks the link between a variable and its value. If nothing else refers to that value, its memory is reclaimed at the next GC. If another variable or a list refers to the same value, the value stays alive.
- Using a freed variable is an error (a compile error for local variables, a runtime error for global variables). Declaring it again with `let` makes it usable again.
- A local variable can be freed only inside the block where it was declared. An inner block such as an `if` or a loop cannot free a local variable from an outer block. Global variables can be freed anywhere.
- Several can be freed at once, as in `free a, b`. Functions cannot be freed.
- Even without `free`, local variables disappear automatically when their block ends.

## Implementation

- Source → lexer → Pratt parser compiling to bytecode in a single pass → stack VM
- Computed-goto dispatch; variables are resolved to slot numbers at compile time
- Instructions that fuse common patterns (`n - 1` → `SUB_K`, `if n < 2` → `JLT_K`, and so on)
- A mark-and-sweep GC that manages strings, lists, and maps. It runs automatically when allocation passes a threshold, and can also be run directly with `gc()`

| Benchmark | Myna | Python 3.13 |
|---|---|---|
| fib(32) | 0.10 s | 0.20 s |
| for loop, 30 million iterations | 0.78 s | 1.69 s |
| while loop, 20 million iterations | 0.58 s | 0.82 s |
| List, 3 million | 0.15 s | 0.37 s |
| Map, 500,000 | 0.08 s | 0.13 s |

## Status

This is release version 1.0.

## License

[MIT](LICENSE) © 2026 Sogwon Choé
