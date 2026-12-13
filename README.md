# Myna

**Myna는 LLM 호출을 언어 안에 넣은 인터프리터 언어(LLM interpreter)입니다.**
일반 코드 사이에서 LLM을 함수처럼 부르고, 결과를 지정한 유형의 값(숫자, 문자열, 리스트, 맵)으로 바로 받아 씁니다.

C 파일 하나(`myna.c`, 약 3천 줄)로 된 바이트코드 인터프리터이며, 외부 라이브러리 없이 C 컴파일러만 있으면 빌드됩니다. 일반 코드는 Python보다 1.5~2배 빠르게 실행됩니다.

```myna
fn 감정(리뷰: string) -> "긍정"|"부정"|"중립" by llm

let 합 = llm("1부터 100까지 3의 배수의 합은?", "int")
print 합 + 1                      # 진짜 정수라서 바로 계산

if 감정("배송은 느렸지만 품질은 최고예요") == "긍정" { print "좋은 리뷰" }
```

## 빌드와 실행

```sh
cc -O2 -o myna myna.c -lm
./myna examples/demo.myn
./myna -d examples/demo.myn          # 컴파일된 바이트코드 보기
./myna --gc-stress examples/demo.myn # 객체를 만들 때마다 GC 실행 (검증용)
```

## 인라인 LLM

- `llm(프롬프트, 유형, 옵션)`: LLM을 불러 결과를 Myna 값으로 받습니다. 유형은 JSON Schema로 바뀌어 전달되고, 돌아온 값이 유형과 맞는지 한 번 더 검사합니다.
- `fn 이름(매개변수) -> 유형 by llm "설명"`: 함수 본문 대신 LLM이 시그니처와 인자를 보고 결과를 만듭니다.
- 옵션: `provider`, `model`, `system`, `input`(긴 데이터). Claude Code 전용: `dir`(작업 폴더), `tools`(허용 도구), `permission`, `bare`
- 셸을 거치지 않고 실행하므로 프롬프트에 어떤 글자가 있어도 안전합니다.

### 제공자 고르기

환경 변수 `MYNA_LLM`으로 고르고, 호출마다 옵션 `{provider: "..."}`로 바꿀 수 있습니다.

| `MYNA_LLM` | 부르는 곳 | 필요한 것 |
|---|---|---|
| `claude` (기본값) | [Claude Code](https://claude.com/claude-code)를 헤드리스로 실행 | 설치와 로그인. 실행 파일은 `MYNA_CLAUDE`로 바꿀 수 있음 |
| `openai` | OpenAI API | `OPENAI_API_KEY` |
| `gemini` | Gemini API (OpenAI 호환 주소) | `GEMINI_API_KEY` |
| `openrouter` | OpenRouter | `OPENROUTER_API_KEY` |
| `ollama` | 로컬 Ollama (`http://localhost:11434`) | 없음 |
| `api` | 그 밖의 OpenAI 호환 서버 | `MYNA_LLM_URL`, 키가 필요하면 `MYNA_LLM_KEY` |

모델은 옵션 `model`이나 환경 변수 `MYNA_LLM_MODEL`로 정합니다. `claude`만 생략할 수 있습니다.

```sh
MYNA_LLM=ollama MYNA_LLM_MODEL=<모델 이름> ./myna examples/llm_demo.myn
MYNA_LLM_URL=http://localhost:8080/v1 MYNA_LLM_MODEL=<모델 이름> ./myna examples/llm_demo.myn
```

`claude`가 아닌 제공자는 `/chat/completions`를 `curl`로 호출하므로 `curl`이 설치되어 있어야 합니다. API 키는 명령줄 인자로 넘기지 않습니다. 유형을 지정하면 `response_format`(JSON Schema)과 프롬프트의 형식 안내를 함께 보내고, 서버가 `response_format`을 거부하면 형식 안내만으로 한 번 더 시도합니다.

### 설치 없이 시험하기

```sh
MYNA_CLAUDE=test/mock_claude.py ./myna examples/llm_test.myn      # 가짜 Claude Code

test/mock_api.py 18080 &                                          # 가짜 OpenAI 호환 서버
MYNA_LLM_URL=http://127.0.0.1:18080/v1 MYNA_LLM_MODEL=mock ./myna examples/llm_api_test.myn
```

## 언어 요약

- 세미콜론 없는 한 줄 한 문장, `{ }` 블록, 한글 식별자
- `let`, `fn`, `if/else`, `while`, `for x in 범위/리스트/맵/문자열`, `break`, `continue`
- 리스트 `[1, 2]`, 맵 `{이름: "값"}`, 클로저 없는 일급 함수
- 선택적 유형 표기: `int number string bool any list map fn`, `[T]`, `{키: T}`, `"a"|"b"`, `T?`. 적은 곳만 실행 중에 검사합니다.
- 내장 함수: `len push pop remove keys values str num type join split input to_json from_json llm` 등

## 구현

- 소스 → 렉서 → Pratt 파서가 한 번에 바이트코드로 컴파일 → 스택 VM
- computed goto 디스패치, 변수는 컴파일 시점에 슬롯 번호로 변환
- 자주 쓰는 패턴을 합친 명령어(`n - 1` → `SUB_K`, `if n < 2` → `JLT_K` 등)
- 문자열, 리스트, 맵을 관리하는 마크-스윕 GC

| 벤치마크 | Myna | Python 3.13 |
|---|---|---|
| fib(32) | 0.10초 | 0.20초 |
| for 루프 3천만 회 | 0.78초 | 1.69초 |
| while 루프 2천만 회 | 0.58초 | 0.82초 |
| 리스트 3백만 | 0.15초 | 0.37초 |
| 맵 50만 | 0.08초 | 0.13초 |

## 상태

v0.3 실험 단계의 프로토타입입니다.
