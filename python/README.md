# mynah-python

Run [Mynah](https://github.com/sogwon/mynah) scripts from Python, for example from a web server. It works like the [Node.js package](https://github.com/sogwon/mynah/blob/main/node/README.md): each script runs as its own `mynah` process, and this package passes it input, collects its output, turns failures into errors, and stops the script together with the agents it started.

It has no dependencies. It needs Python 3.8 or later and the `mynah` program: on the `PATH`, in the `MYNAH_BIN` environment variable, or given with `bin=`.

```sh
pip install mynah-python
```

## Getting the result

The script reads its input with `from_json(input())` and prints its result as JSON on the last line.

```mynah
# summarize.myn
agent claude

let req = from_json(input())
print(to_json(ask(claude) -> {"summary": string, "tags": [string]} /* Summarize: ${req["text"]} */))
```

```python
import mynah

result = mynah.run("scripts/summarize.myn", input={"text": text}, timeout=180)
summary = result.json()["summary"]
```

In asyncio code such as FastAPI, use `await mynah.arun(...)`. Cancelling the task stops the script and its agents.

## Reading output as it is printed

`stream` and `astream` yield each line as soon as `mynah` writes it out. Leaving the loop early stops the script and its agents. Close the iterator when you leave early (`contextlib.closing`, or `contextlib.aclosing` for `astream`) so that it happens right away.

```python
# FastAPI, Server-Sent Events
from fastapi.responses import StreamingResponse
import json, mynah

@app.get("/review")
async def review(files: str):
    async def events():
        try:
            async for line in mynah.astream("scripts/review.myn", input=files.split(",")):
                yield f"data: {line}\n\n"
        except mynah.MynahError as e:
            yield f"event: error\ndata: {json.dumps(str(e))}\n\n"
    return StreamingResponse(events(), media_type="text/event-stream")
```

When the output goes to a program instead of a screen, `mynah` writes it out when an `ask` starts, when `sleep()` is called, and when the script ends. To send a line right away in between, call `sleep(0)` after printing it.

## Arguments

All four functions take the script path and these keyword arguments.

| Argument | Meaning |
| --- | --- |
| `input` | Written to standard input. `str` or `bytes` as is; any other value as one line of JSON. Without it, `input()` returns `nil` |
| `args` | The script's arguments: `args()` |
| `cwd`, `env` | Working directory and environment. The script path is read from `cwd` |
| `log` | Log file path. By default nothing is logged |
| `bin` | The `mynah` program |
| `timeout` | Seconds before the script and its agents are stopped |

`run` and `arun` return a `Result` with `stdout`, `stderr`, `lines`, and `json()` (the last line that is not empty, parsed as JSON).

## Errors

Failures raise `mynah.MynahError` with `kind`, `exit_code`, `stdout`, and `stderr`. The `kind` values are those of the [Node.js package](https://github.com/sogwon/mynah/blob/main/node/README.md#errors), except `aborted`: cancelling an asyncio task raises `CancelledError` as usual.

For running scripts safely, see the [Node.js package](https://github.com/sogwon/mynah/blob/main/node/README.md#running-scripts-safely).

## Tests

```sh
cc -O2 -o mynah mynah.c -lm   # in the repository root
cd python && python3 -m unittest discover -s tests
```
