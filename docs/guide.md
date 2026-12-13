# Myna guide

This is a guide for people using Myna for the first time. Work through it in order from the top.
To look up just the rules quickly, see the [grammar reference](grammar.md).

## 1. What kind of language is Myna

Myna is a small scripting language where **asking an AI agent takes one line of code**.
The agent's answer arrives not as prose but as a value such as a number, a list, or a map, ready to use in calculations and conditions.

```myna
agent claude

let review = "Shipping was slow, but the quality is the best"
let sentiment = ask() -> ["positive", "negative", "neutral"] /* What is the sentiment of this review? ${review} */
if sentiment == "positive" { print("Good review") }
```

Agents are called by running command-line programs installed on your computer (Claude Code, Codex CLI, Gemini CLI, and so on).
Myna does not handle API keys; each program takes care of its own login.

## 2. Installing and the first run

All you need is a C compiler.

```sh
cc -O2 -o myna myna.c -lm
```

Create a file named `hello.myn`:

```myna
print("Hello, Myna!")
```

And run it.

```sh
./myna hello.myn
```

There are three basic rules.

- Write one statement per line. There are no semicolons.
- From `#` to the end of the line is a comment.
- Names (variables, functions) can be written in Korean.

## 3. Values and variables

Variables are made with `let`.

```myna
let age = 29
let height = 171.5
let name = "Minji"
let student = true
let nothing = nil

age = 30             # change the value
age += 1             # += -= *= /=
print(age, height, name, student, nothing)
```

Arithmetic and comparison look the way you expect.

```myna
print(7 + 2, 7 - 2, 7 * 2, 7 / 2, 7 % 2)     # 9 5 14 3.5 1
print(1 < 2, 1 == 1, 1 != 2)                 # true true true
print(true and false, true or false, not true)
```

To change the kind of a value, call the type name like a function.

```myna
print(int("42") + 1)          # 43
print(number("3.5") * 2)      # 7
print(string(29) + " years")  # 29 years
print(int(7.9), bool(0))      # 7 true
print(number("abc"))          # nil — nil when it cannot be read as a number
```

## 4. Strings

Strings are written in double quotes. An expression inside `${ }` puts its value at that spot.

```myna
let name = "Minji"
let scores = [90, 85]
print("name: ${name}, average: ${(scores[0] + scores[1]) / 2}")
print("literally: \${name}")
print("line\nbreak", "quotes \"inside\"")
```

These are the string tools you will use most.

```myna
let text = "crème,brûlée"
print(len(text))                     # 12 (number of characters)
print(split(text, ","))              # ["crème", "brûlée"]
print(string(["a", "b"], "-"))       # a-b
print("brûlée" in text)              # true
for ch in "éü" { print(ch) }
print(list("éü"))                    # ["é", "ü"]
```

## 5. Lists

A list holds values in order. Indexes count from 0.

```myna
let fruits = ["apple", "pear", "fig"]
print(fruits[0], fruits[-1])   # apple fig  (-1 is the first from the end)
print(fruits[9])               # nil — a slot that does not exist is nil
fruits[0] = "grape"            # change the value of an existing slot
print(len(fruits), "pear" in fruits)
```

To change a list, use methods of the form `list.name(...)`.

```myna
let queue = [3, 1, 2]
queue.push(5)              # append to the end                [3, 1, 2, 5]
queue.push([7, 1])         # append the elements of a list    [3, 1, 2, 5, 7, 1]
print(queue.pop())         # remove from the end → 1
print(queue.shift())       # remove from the front → 3
queue.remove(5)            # remove every element whose value is 5
queue.sort()               # sort from the smallest value
print(queue)               # [1, 2, 7]
```

Things to know:

- You cannot join lists with `+`. Use `push`.
- When `push` is given a list, the elements inside go in one by one. To put the whole list in as a single element, wrap it once more: `table.push([[1, 2]])`.
- `pop()` or `shift()` on an empty list gives `nil`.

## 6. Maps

A map holds keys paired with values. Literal text keys take quotes.

```myna
let person = {"name": "Minji", "age": 29}
print(person["name"])          # Minji
print(person["address"])       # nil — a missing key is nil
person["city"] = "Seoul"       # put a value in (if the key exists, its value changes)
person["age"] += 1
print("age" in person, len(person))
```

**An unquoted name is a variable.** You can keep a key in a variable and use it.

```myna
let subject = "math"
let grades = {"Korean": 90, subject: 85}   # the value of the variable 'subject', "math", is the key
print(grades[subject], grades["math"])     # 85 85
```

Map methods have the same names as list methods.

```myna
let settings = {"color": "blue", "size": 10}
settings.push({"size": 20, "bold": true})  # merge maps. For equal keys, the later value wins
settings.remove("bold")                    # remove by key
settings.remove(["missing_key", "color"])  # remove several keys. Missing keys are skipped
print(settings)                            # {"size": 20}

let scores = {"Minji": 90, "Garam": 82, "Haneul": 75}
scores.sort()                  # sort by key
print(scores)
scores.sort_by_value()         # sort by value
print(scores)
print(list(scores))            # the list of keys
```

Text that matches a reserved word, such as `if`, `list`, or `string`, cannot be used as a key.

## 7. Conditions and loops

```myna
let score = 82
if score >= 90 {
  print("excellent")
} else if score >= 80 {
  print("average")
} else {
  print("needs work")
}
```

`for` goes over a range, a list, a map, or a string.

```myna
for i in 0..3 { print(i) }                    # 0 1 2

let fruits = ["apple", "pear"]
for name in fruits { print(name) }
for i in 0..len(fruits) { print(i, fruits[i]) }

let values = {"a": 1, "b": 2}
for key in values { print(key, values[key]) } # a map goes over its keys
```

`while` repeats as long as the condition is true. `break` leaves the loop and `continue` moves on to the next round.

```myna
let n = 0
while true {
  n += 1
  if n % 2 == 0 { continue }
  if n > 7 { break }
  print(n)                                    # 1 3 5 7
}
```

## 8. Functions and types

```myna
fn add(a, b) {
  return a + b
}
print(add(1, 2))
```

If you write types on the parameters and the result, they are checked at run time. Places you do not annotate are not checked.

```myna
fn average(points: [number]) -> number {
  let sum = 0
  for p in points { sum += p }
  return sum / len(points)
}

let name: string = "Minji"
let age: int? = nil                   # int or nil
print(average([90, 85.5]), name, age)
```

| Type annotation | Meaning |
|---|---|
| `int` `number` `string` `bool` `any` `list` `map` `fn` | Basic types |
| `[string]` | A list of strings |
| `{name: string, age: int}` | A map that has those keys (in a type, keys do not take quotes) |
| `["positive", "negative"]` | One of these strings |
| `int?` | `int` or `nil` |

If a type does not match, the run stops and tells you what was wrong.

## 9. Asking an agent

### Declaration

Declare the agents you use **at the top of the file**. The first one declared is the default agent.

```myna
agent claude                                             # Claude Code
agent reviewer = claude {model: "sonnet", tools: ["Read", "Grep"], dir: "."}
agent coder = codex                                      # Codex CLI
agent gem = gemini                                       # Gemini CLI
agent mine = cli {cmd: "my-agent", args: ["--quiet"]}    # any other program
```

The options are `cmd` (the executable), `args`, `model`, `system` (system prompt), and `dir` (working folder),
and `claude` also has `tools`, `permission`, and `bare`.

### Calling

Call in the form `ask(name) -> type /* prompt */`.

```myna
agent claude

let answer = ask() /* Why the sea is blue, in one sentence */    # received as a string
let sum = ask() -> int /* What is the sum of the multiples of 3 from 1 to 100? */
print(sum + 1)                                                   # a real number, so you can compute right away

let schedule = ask(claude) -> [{time: string, place: string}] /*
  Pull the appointments out of the following memo.

  Tomorrow 10 o'clock meeting room A, 3 in the afternoon at the cafe
*/
for item in schedule { print(item["time"], item["place"]) }
```

- If you leave the name empty, as in `ask()`, the default agent is asked.
- If you write `-> type`, you receive a value of that shape; if you omit it, you receive a string.
- What is inside `/* */` is not a comment but the text sent to the agent. It can span multiple lines.
- `${expr}` inside the text is replaced by its value. Lists and maps go in as JSON.
- `ask` can be used anywhere a value is needed: `if ask() -> bool /* ... */ { ... }`.

Wrapping a call in a function makes it handy to use.

```myna
agent claude

fn summarize(text: string) -> [string] {
  return ask() -> [string] /*
    Pull out the key points of the following text in at most three lines.

    ${text}
  */
}
```

### Asking several agents at once

One agent call can take a while. If you write `async` in front of `ask`, the agent starts and your script moves on to the next line without waiting. Start several, then wait for all of them with `await`.

```myna
agent claude

let pros = async ask() -> [string] /* Three advantages of remote work */
let cons = async ask() -> [string] /* Three disadvantages of remote work */
await(pros, cons)                # both agents work at the same time; wait here for both
print(len(pros), len(cons))      # from here on they are ordinary lists
```

- What `async ask` gives you is a value that has not arrived yet. You can keep it in a variable, put it in a list, or pass it to your own function, and none of that waits.
- The moment you actually use it (compute with it, print it, test it in an `if`), Myna waits for the answer first. So forgetting `await` does not give a wrong result; `await` is for waiting for several in one place.
- `await` also looks inside lists and maps. For a loop, collect the pending values and await the list:

```myna
let summaries = []
for topic in ["lists", "maps", "strings"] {
  summaries.push(async ask() /* Explain ${topic} in one sentence */)
}
await(summaries)
for s in summaries { print(s) }
```

- To reuse a variable, just assign again without `let`: `pros = async ask() -> [string] /* ... */`.
- If an agent fails, the error appears at the line where its value is waited for.
- At most 8 agents run at the same time; the next `async ask` waits for a free place. Agents still running when the script ends are stopped.
- Agents that change files in the same folder at the same time can overwrite each other. Use `async` for reading and thinking, or give each agent its own folder with the `dir` option.

### Trying it without installing anything

The repository includes mock agents. Use them to try out the flow without a real agent.

```myna
agent mock = claude {cmd: "test/mock_claude.py"}
print(ask() -> int /* any number */)
```

## 10. Input, arguments, and logging

```myna
let argv = args()                    # ./myna file.myn a 3  →  ["a", "3"]
let name = input("Name: ")           # read one line. Always a string
let age = int(input("Age: "))        # convert it to use it as a number
log("received", name, age)           # write to the log file only, not to the screen
sleep(0.5)                           # pause for 0.5 seconds
```

Everything that appears on the screen during a run is **also written to the log file automatically.**
The log file is created next to the script under the same name (`a.myn` → `a.log`), and you can change it with `--log`.

```sh
./myna --log run.log script.myn arg1 arg2
```

```
# script.myn

(2026-01-02 03:04:05 start)

Name: Minji
received Minji 29
[ask] claude: Pull out the key points of the following text in at most three lines. …
[answer] claude: ["first", "second"]

(2026-01-02 03:04:12 end)
```

- `print` output, the prompt text and input of `input`, and error messages are recorded exactly as they appeared on screen.
- A prompt sent to an agent is recorded as `[ask]`, up to 100 characters, and the returned result as `[answer]`.
- The file is not cleared on each run; new output is appended to the end.

## 11. Freeing variables

When you are done with a large value, you can remove the variable with `free`.

```myna
let lines = []
for i in 0..1000 { lines.push("line ${i}") }
let count = len(lines)
free lines               # from here on, 'lines' is no longer a variable
gc()                     # when you want the memory back right away
print(count)
```

Even without `free`, variables made inside a block disappear when the block ends.

## 12. See also

- [`examples/sample.myn`](../examples/sample.myn) — a report card example that gathers what this guide covers into one program
- [`examples/features.myn`](../examples/features.myn) — short examples for each feature
- [grammar reference](grammar.md) — every rule collected in tables
