# Myna

**Myna는 AI 에이전트 호출을 언어 안에 넣은 인터프리터 언어입니다.**
쓸 에이전트를 파일 맨 위에 `agent`로 선언해 두고, 일반 코드 사이에서 `ask`와 프롬프트 블록(`/* */`)으로 부릅니다. 결과는 지정한 유형의 값(숫자, 문자열, 리스트, 맵)으로 바로 받아 씁니다.

C 파일 하나(`myna.c`, 약 3천 줄)로 된 바이트코드 인터프리터이며, 외부 라이브러리 없이 C 컴파일러만 있으면 빌드됩니다. 일반 코드는 Python보다 1.5~2배 빠르게 실행됩니다.

```myna
agent claude                              # 처음 선언한 에이전트가 기본값
agent 코덱스 = codex

let 합 = ask(claude) -> int /*
  1부터 100까지 3의 배수의 합은?
*/
print(합 + 1)                              # 진짜 정수라서 바로 계산

let 리뷰 = "배송은 느렸지만 품질은 최고예요"
if ask(코덱스) -> "긍정"|"부정"|"중립" /* 이 리뷰의 감정은? ${리뷰} */ == "긍정" { print("좋은 리뷰") }
```

## 빌드와 실행

```sh
cc -O2 -o myna myna.c -lm
./myna examples/demo.myn
./myna -d examples/demo.myn          # 컴파일된 바이트코드 보기
./myna --gc-stress examples/demo.myn # 객체를 만들 때마다 GC 실행 (검증용)
./myna --manual-gc examples/demo.myn # GC를 자동으로 돌리지 않고 gc()를 부를 때만 실행
```

## AI 에이전트

### 선언

쓸 에이전트는 파일 맨 위, 다른 문장보다 앞에 선언합니다. **처음 선언한 에이전트가 기본 에이전트**입니다.

```myna
agent claude                                                  # 이름과 종류가 같을 때
agent 검토자 = claude {model: "sonnet", tools: ["Read", "Grep"], dir: "."}
agent 코덱스 = codex {model: "<모델 이름>"}
agent 제미니 = gemini
agent 내것 = cli {cmd: "my-agent", args: ["--quiet"]}
```

에이전트는 모두 **명령줄 프로그램(CLI)을 실행하는 방식**으로 부릅니다. Myna는 API 키를 다루지 않으며, 로그인은 각 CLI가 알아서 합니다.

| 종류 | 실행하는 명령 | 결과 받는 방법 |
|---|---|---|
| `claude` | [Claude Code](https://claude.com/claude-code): `claude -p --output-format json ... -- 프롬프트` | JSON 출력, 유형은 `--json-schema`로 전달 |
| `codex` | Codex CLI: `codex exec --skip-git-repo-check -- 프롬프트` | 표준 출력 |
| `gemini` | Gemini CLI: `gemini -p 프롬프트` | 표준 출력 |
| `cli` | 그 밖의 프로그램: `cmd [args...] 프롬프트` | 표준 출력 |

옵션 값은 글자 그대로 적습니다(문자열, `true`/`false`, 문자열 리스트).

- 공통: `cmd`(실행 파일, `cli`는 필수), `args`(덧붙일 실행 인자), `model`, `system`(시스템 프롬프트), `dir`(작업 폴더)
- `claude` 전용: `tools`(허용 도구), `permission`, `bare`

표준 출력으로 답하는 종류(`codex`, `gemini`, `cli`)는 유형을 지정하면 프롬프트 끝에 JSON Schema 안내를 붙이고, 돌아온 글에서 JSON을 꺼내 읽습니다. `system`은 프롬프트 앞에 붙입니다. `cli`는 `model` 옵션 대신 `args`로 직접 넘깁니다.

### 호출

선언은 `agent`, 호출은 `ask`로 씁니다. `agent`를 식 자리에 쓰면 컴파일 오류가 납니다.

```myna
ask(에이전트 이름) -> 돌려받을 유형 /*
  프롬프트 내용
  프롬프트 내용
*/
```

- 이름을 비운 `ask()`는 기본 에이전트를 씁니다. 괄호는 생략할 수 없습니다.
- `-> 유형`을 생략하면 답을 문자열로 받습니다. 유형은 변수에 쓰는 표기와 같습니다: `int number string bool`, `[T]`, `{키: T}`, `"a"|"b"`, `T?`. 유형은 JSON Schema로 바뀌어 전달되고, 돌아온 값이 유형과 맞는지 한 번 더 검사합니다.
- `/* */` 안은 주석이 아니라 에이전트에 보낼 글입니다. 여러 줄을 쓸 수 있고, 앞뒤 빈 줄과 공통 들여쓰기는 걷어냅니다.
- `${식}`은 그 자리에 식의 값을 넣습니다(리스트와 맵은 JSON으로).
- 글자 그대로의 `${`는 `\$`로, 블록을 닫지 않는 `*/`는 `\*/`로 적습니다.
- 호출은 식이므로 `let`, `if`, `return`, 함수 인자 어디에나 쓸 수 있습니다.
- 셸을 거치지 않고 실행하므로 프롬프트에 어떤 글자가 있어도 안전합니다.

```myna
fn 요약(글: string) -> {제목: string, 핵심: [string]} {
  return ask(검토자) -> {제목: string, 핵심: [string]} /*
    다음 글을 세 줄 이내 핵심으로 요약해줘.

    ${글}
  */
}
```

### 설치 없이 시험하기

가짜 Claude Code(`test/mock_claude.py`)와 표준 출력으로 답하는 가짜 CLI(`test/mock_cli.py`)로 시험합니다.

```sh
./myna examples/agent_test.myn
```

## 언어 요약

- 세미콜론 없는 한 줄 한 문장, `{ }` 블록, 한글 식별자
- 호출은 반드시 괄호를 붙입니다: `print(값, ...)`, `ask()`, `f(x)`. `print x`나 괄호 없는 `ask`는 컴파일 오류입니다.
- `agent`, `ask`, `let`, `free`, `fn`, `if/else`, `while`, `for x in 범위/리스트/맵/문자열`, `break`, `continue`
- 리스트 `[1, 2]`, 맵 `{이름: "값"}`, 클로저 없는 일급 함수
- 맵의 값은 `m["이름"]`이나 `m[키변수]`로 읽고 씁니다. `m.이름` 표기는 없습니다.
- 선택적 유형 표기: `int number string bool any list map fn`, `[T]`, `{키: T}`, `"a"|"b"`, `T?`. 적은 곳만 실행 중에 검사합니다.
- 유형 이름 `int number string bool any list map`은 예약어라서 변수나 함수 이름으로 쓸 수 없습니다. 맵을 만들 때의 키 이름으로도 그대로 쓸 수 없으며, 그런 키는 `{"list": [1]}`처럼 따옴표로 적습니다.
- 내장 함수: `print len push pop remove keys values str num type join split input to_json from_json gc` 등

## 변수 해제

변수는 `let`으로 선언하고, 다 쓴 변수는 `free`로 해제할 수 있습니다.

```myna
let 로그 = ask() -> [string] /* 로그 파일을 읽어줘 */
let 개수 = len(로그)
free 로그              # 여기서부터 '로그'는 없는 변수
gc()                   # 바로 메모리를 돌려받고 싶을 때
```

- `free`는 변수와 값의 연결을 끊습니다. 그 값을 가리키는 곳이 더 없으면 다음 GC 때 메모리가 회수됩니다. 다른 변수나 리스트가 같은 값을 가리키고 있으면 값은 살아 있습니다.
- 해제한 변수를 쓰면 오류입니다(지역 변수는 컴파일 오류, 전역 변수는 실행 오류). `let`으로 새로 선언하면 다시 쓸 수 있습니다.
- 지역 변수는 선언한 블록 안에서만 해제할 수 있습니다. `if`나 반복문 같은 안쪽 블록에서 바깥 지역 변수를 해제할 수 없습니다. 전역 변수는 어디서든 해제할 수 있습니다.
- `free a, b`처럼 여러 개를 한 번에 해제할 수 있습니다. 함수는 해제할 수 없습니다.
- `free`를 쓰지 않아도 지역 변수는 블록이 끝나면 자동으로 사라집니다.

## 구현

- 소스 → 렉서 → Pratt 파서가 한 번에 바이트코드로 컴파일 → 스택 VM
- computed goto 디스패치, 변수는 컴파일 시점에 슬롯 번호로 변환
- 자주 쓰는 패턴을 합친 명령어(`n - 1` → `SUB_K`, `if n < 2` → `JLT_K` 등)
- 문자열, 리스트, 맵을 관리하는 마크-스윕 GC. 할당량이 기준을 넘으면 자동으로 실행되고, `gc()`로 직접 실행할 수도 있음

| 벤치마크 | Myna | Python 3.13 |
|---|---|---|
| fib(32) | 0.10초 | 0.20초 |
| for 루프 3천만 회 | 0.78초 | 1.69초 |
| while 루프 2천만 회 | 0.58초 | 0.82초 |
| 리스트 3백만 | 0.15초 | 0.37초 |
| 맵 50만 | 0.08초 | 0.13초 |

## 상태

v0.3 실험 단계의 프로토타입입니다.
