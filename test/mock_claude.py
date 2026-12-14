#!/usr/bin/env python3
# A mock program for tests that imitates the output format of Claude Code (claude -p --output-format json)
import json, os, sys

sys.stdout.reconfigure(encoding="utf-8")   # Windows would otherwise answer in the system code page

argv = sys.argv[1:]
schema = None
opts = {}
i = 0
prompt = None
while i < len(argv):
    a = argv[i]
    if a == "--":
        prompt = argv[i + 1]; break
    if a in ("--output-format", "--json-schema", "--model", "--append-system-prompt",
             "--permission-mode", "--allowedTools"):
        opts[a] = argv[i + 1]; i += 2; continue
    opts[a] = True; i += 1

if "--json-schema" in opts:
    schema = json.loads(opts["--json-schema"])   # check that it is JSON, as the real claude does

def gen(s):
    if "enum" in s: return s["enum"][0]
    t = s.get("type")
    if t == "string": return "example"
    if t == "number": return 3.5
    if t == "integer": return 7
    if t == "boolean": return True
    if t == "array": return [gen(s["items"]), gen(s["items"])]
    if t == "object": return {k: gen(v) for k, v in s["properties"].items()}
    return None

# "SLEEP <seconds> <rest>": answer <rest> after a delay (for testing async ask)
if prompt and prompt.startswith("SLEEP "):
    import time
    _, secs, prompt = prompt.split(" ", 2)
    time.sleep(float(secs))

out = {"type": "result", "subtype": "success", "is_error": False, "session_id": "mock"}
if prompt == "ERROR":
    out.update(is_error=True, result="mock error: authentication required")
elif prompt == "CRASH":
    print("this is not JSON"); sys.exit(1)
elif prompt == "ARGS":
    out["result"] = json.dumps(argv, ensure_ascii=False)
elif prompt == "PWD":
    out["result"] = os.getcwd()
elif prompt == "BADFORMAT":
    out["result"] = "an answer that ignores the format"
elif prompt == "WRONGTYPE":
    out["result"] = ""; out["structured_output"] = {"value": "wrong value"}
elif schema is not None:
    out["result"] = ""
    out["structured_output"] = gen(schema)
    out["schema_seen"] = schema
else:
    out["result"] = "mock answer: " + prompt
print(json.dumps(out, ensure_ascii=False))
