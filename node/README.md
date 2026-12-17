# mynah-node

Run [Mynah](https://github.com/sogwon/mynah) scripts from Node.js, for example from a web server. Each script runs as its own `mynah` process; this package passes it input, collects its output, turns failures into errors, and stops the script together with the agents it started.

It has no dependencies. It needs Node.js 18 or later and the `mynah` program: on the `PATH`, in the `MYNAH_BIN` environment variable, or given with the `bin` option.

```sh
npm install mynah-node
```

## Getting the result

The script reads its input with `from_json(input())` and prints its result as JSON on the last line.

```mynah
# summarize.myn
agent claude

let req = from_json(input())
print(to_json(ask(claude) -> {"summary": string, "tags": [string]} /* Summarize: ${req["text"]} */))
```

```js
const { run, MynahError } = require('mynah-node');

const result = await run('scripts/summarize.myn', { input: { text }, timeout: 180_000 });
const { summary, tags } = result.json();
```

## Reading output as it is printed

`stream` yields each line as soon as `mynah` writes it out. Leaving the loop early (a closed connection, `break`, an exception) stops the script and its agents.

```js
const { stream } = require('mynah-node');

// Server-Sent Events
res.writeHead(200, { 'Content-Type': 'text/event-stream' });
const ac = new AbortController();
req.on('close', () => ac.abort());
try {
  for await (const line of stream('scripts/review.myn', { input: files, signal: ac.signal })) {
    res.write(`data: ${line}\n\n`);
  }
} catch (e) {
  res.write(`event: error\ndata: ${JSON.stringify(e.message)}\n\n`);
}
res.end();
```

When the output goes to a program instead of a screen, `mynah` writes it out when an `ask` starts, when `sleep()` is called, and when the script ends. To send a line right away in between, call `sleep(0)` after printing it.

## Options

| Option | Meaning |
| --- | --- |
| `input` | Written to standard input. A string or Buffer as is; any other value as one line of JSON. Without it, `input()` returns `nil` |
| `args` | The script's arguments: `args()` |
| `cwd`, `env` | Working directory and environment. The script path is read from `cwd` |
| `log` | Log file path. By default nothing is logged |
| `bin` | The `mynah` program |
| `timeout` | Milliseconds before the script and its agents are stopped |
| `signal` | An `AbortSignal` that stops the script and its agents |

## Errors

Both functions throw a `MynahError` with `kind`, `exitCode`, `stdout`, and `stderr`. Its message is what `mynah` printed to standard error.

| `kind` | When |
| --- | --- |
| `compile` | A compile error (exit code 65) |
| `runtime` | A runtime error, including a failed agent or an answer that does not match `-> type` (exit code 70) |
| `file` | The script file cannot be opened (exit code 74) |
| `spawn` | The `mynah` program cannot be run |
| `timeout`, `aborted` | Stopped by `timeout` or `signal` |
| `output` | `json()` found no output |

## Running scripts safely

Run only scripts that are on the server, and pass what users send as `input`, never as code. A user's text inserted into a prompt with `${}` can try to steer the agent, so give a `claude` agent only the `tools` it needs and a `dir` it may work in.

## Tests

```sh
cc -O2 -o mynah mynah.c -lm   # in the repository root
cd node && npm test
```
