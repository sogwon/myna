#!/usr/bin/env python3
# 표준 출력으로 답하는 CLI 에이전트(codex exec, gemini -p 등)를 흉내 내는 테스트용 모의 프로그램
# 마지막 인자가 프롬프트다. 유형이 있으면 프롬프트 끝에 "JSON Schema: {...}"가 붙어 온다.
import json, os, sys

MARK = "JSON Schema: "
argv = sys.argv[1:]
full = argv[-1]
segs = full.split("\n\n")
prompt = segs[1] if segs[0].startswith("[시스템]") and len(segs) > 1 else segs[0]   # system 옵션은 앞에 붙어 온다

def gen(s):
    if "enum" in s: return s["enum"][0]
    if "anyOf" in s: return gen(s["anyOf"][0])
    t = s.get("type")
    if t == "string": return "예시"
    if t == "number": return 3.5
    if t == "integer": return 7
    if t == "boolean": return True
    if t == "array": return [gen(s["items"]), gen(s["items"])]
    if t == "object": return {k: gen(v) for k, v in s["properties"].items()}
    return None

if prompt == "ERROR":
    print("모의 오류: 로그인이 필요합니다", file=sys.stderr); sys.exit(1)
elif prompt == "EMPTY":
    pass
elif prompt == "ARGS":
    print(json.dumps(argv, ensure_ascii=False))
elif prompt == "PWD":
    print(os.getcwd())
elif prompt == "WRONGTYPE":
    print('{"value": "엉뚱한 값"}')
elif prompt == "BADFORMAT":
    print("JSON이 아닌 답")
elif MARK in full:                              # 형식 안내를 보고 답하는 모델 흉내 (앞뒤에 군말을 붙인다)
    schema = json.loads(full[full.index(MARK) + len(MARK):])
    print("결과입니다:\n```json\n" + json.dumps(gen(schema), ensure_ascii=False) + "\n```")
else:
    print("모의 답: " + full)
