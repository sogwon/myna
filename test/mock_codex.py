#!/usr/bin/env python3
# Codex CLI(codex exec --output-schema 파일 -o 파일 -)를 흉내 내는 테스트용 모의 프로그램
# 프롬프트는 표준 입력으로 받고, 마지막 답은 -o 로 받은 파일에 쓴다.
import json, os, sys

argv = sys.argv[1:]
if not argv or argv[0] != "exec":
    sys.stderr.write("mock_codex: 'exec' 하위 명령이 필요합니다\n"); sys.exit(2)
opts = {}
positional = []
i = 1
while i < len(argv):
    a = argv[i]
    if a in ("--model", "--sandbox", "--output-schema", "--output-last-message", "--color"):
        opts[a] = argv[i + 1]; i += 2; continue
    if a.startswith("--"):
        opts[a] = True; i += 1; continue
    positional.append(a); i += 1
if positional != ["-"]:
    sys.stderr.write("mock_codex: 프롬프트는 '-'(표준 입력)로 받아야 합니다\n"); sys.exit(2)
prompt = sys.stdin.read()

schema = None
if "--output-schema" in opts:
    with open(opts["--output-schema"], encoding="utf-8") as f:
        schema = json.load(f)

def check_strict(s):
    # OpenAI 구조화 출력처럼: 객체는 additionalProperties=false, 모든 키가 required
    if s.get("type") == "object":
        if s.get("additionalProperties") is not False or sorted(s.get("required", [])) != sorted(s["properties"]):
            sys.stderr.write("mock_codex: 스키마가 엄격 모드 조건을 지키지 않습니다\n"); sys.exit(1)
        for v in s["properties"].values(): check_strict(v)
    elif s.get("type") == "array":
        check_strict(s["items"])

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

sys.stderr.write("mock_codex: 진행 상황은 표준 오류로 나갑니다\n")
if prompt == "ERROR":
    sys.stderr.write("모의 오류: 로그인이 필요합니다\n"); sys.exit(1)
elif prompt == "ARGS":
    # 임시 파일 경로는 실행할 때마다 달라지므로 가린다
    shown = ["<파일>" if a.startswith("/tmp/myna-") else a for a in argv]
    answer = json.dumps(shown, ensure_ascii=False)
elif prompt == "PWD":
    answer = os.getcwd()
elif prompt == "EMPTY":
    answer = ""
elif prompt == "BADFORMAT":
    answer = "형식을 지키지 않은 답"
elif prompt == "WRONGTYPE":
    answer = json.dumps({"value": "엉뚱한 값"}, ensure_ascii=False)
elif schema is not None:
    check_strict(schema)
    answer = json.dumps(gen(schema), ensure_ascii=False)
else:
    answer = "모의 답: " + prompt

with open(opts["--output-last-message"], "w", encoding="utf-8") as f:
    f.write(answer)
print(answer)
