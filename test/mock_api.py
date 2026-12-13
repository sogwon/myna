#!/usr/bin/env python3
# OpenAI 호환 API(POST /v1/chat/completions)를 흉내 내는 테스트용 모의 서버
# 사용법: test/mock_api.py [포트]   (기본 18080)
import json, sys
from http.server import BaseHTTPRequestHandler, HTTPServer

MARK = "JSON Schema: "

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

class Handler(BaseHTTPRequestHandler):
    def log_message(self, *a): pass

    def reply(self, code, obj):
        data = json.dumps(obj, ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        raw = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if self.path != "/v1/chat/completions":
            return self.reply(404, {"error": {"message": "없는 주소: " + self.path}})
        req = json.loads(raw)
        model = req["model"]
        user = req["messages"][-1]["content"]
        prompt = user.split("\n\n")[0]
        fmt = req.get("response_format")

        if prompt == "ERROR":
            return self.reply(401, {"error": {"message": "모의 오류: 키가 올바르지 않습니다"}})
        if model == "nofmt" and fmt:            # response_format을 모르는 서버 흉내
            return self.reply(400, {"error": {"message": "response_format은 지원하지 않습니다"}})
        if prompt == "ECHO":                    # 받은 요청을 그대로 돌려준다
            content = json.dumps({"auth": self.headers.get("Authorization"), "model": model,
                                  "roles": [m["role"] for m in req["messages"]],
                                  "system": req["messages"][0]["content"] if len(req["messages"]) > 1 else None,
                                  "user": user, "format": bool(fmt)}, ensure_ascii=False)
        elif prompt == "WRONGTYPE":
            content = '{"value": "엉뚱한 값"}'
        elif prompt == "BADFORMAT":
            content = "JSON이 아닌 답"
        elif fmt:
            content = json.dumps(gen(fmt["json_schema"]["schema"]), ensure_ascii=False)
        elif MARK in user:                      # 글로 적힌 형식 안내만 보고 답하는 모델 흉내
            schema = json.loads(user[user.index(MARK) + len(MARK):])
            content = "결과입니다:\n```json\n" + json.dumps(gen(schema), ensure_ascii=False) + "\n```"
        else:
            content = "모의 답(" + model + "): " + user
        self.reply(200, {"id": "mock", "object": "chat.completion", "model": model,
                         "choices": [{"index": 0, "finish_reason": "stop",
                                      "message": {"role": "assistant", "content": content}}]})

port = int(sys.argv[1]) if len(sys.argv) > 1 else 18080
HTTPServer(("127.0.0.1", port), Handler).serve_forever()
