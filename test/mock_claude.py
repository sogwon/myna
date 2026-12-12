#!/usr/bin/env python3
# Claude Code(claude -p --output-format json)의 출력 형식을 흉내 내는 테스트용 모의 프로그램
import json, os, sys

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
    schema = json.loads(opts["--json-schema"])   # 실제 claude처럼 JSON인지 검사

def gen(s):
    if "enum" in s: return s["enum"][0]
    t = s.get("type")
    if t == "string": return "예시"
    if t == "number": return 3.5
    if t == "integer": return 7
    if t == "boolean": return True
    if t == "array": return [gen(s["items"]), gen(s["items"])]
    if t == "object": return {k: gen(v) for k, v in s["properties"].items()}
    return None

out = {"type": "result", "subtype": "success", "is_error": False, "session_id": "mock"}
if prompt == "ERROR":
    out.update(is_error=True, result="모의 오류: 인증이 필요합니다")
elif prompt == "CRASH":
    print("이건 JSON이 아님"); sys.exit(1)
elif prompt == "ARGS":
    out["result"] = json.dumps(argv, ensure_ascii=False)
elif prompt == "PWD":
    out["result"] = os.getcwd()
elif prompt == "STDIN":
    out["result"] = sys.stdin.read()
elif prompt == "BADFORMAT":
    out["result"] = "형식을 지키지 않은 답"
elif prompt == "WRONGTYPE":
    out["result"] = ""; out["structured_output"] = {"value": "엉뚱한 값"}
elif schema is not None:
    out["result"] = ""
    out["structured_output"] = gen(schema)
    out["schema_seen"] = schema
else:
    out["result"] = "모의 답: " + prompt
print(json.dumps(out, ensure_ascii=False))
