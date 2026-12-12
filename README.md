# Myna

**Myna는 LLM 호출을 언어 안에 넣은 인터프리터 언어(LLM interpreter)입니다.**
일반 코드 사이에서 Claude나 Codex 같은 코딩 에이전트를 함수처럼 부르고, 결과를 지정한 유형의 값(숫자, 문자열, 리스트, 맵)으로 바로 받아 씁니다.

C 파일 하나(`myna.c`, 약 3천 줄)로 된 바이트코드 인터프리터이며, 외부 라이브러리 없이 C 컴파일러만 있으면 빌드됩니다. 일반 코드는 Python보다 1.5~2배 빠르게 실행됩니다.

```myna
fn 감정(리뷰: string) -> "긍정"|"부정"|"중립" by claude

let 합 = claude("1부터 100까지 3의 배수의 합은?", "int")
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

- `claude(프롬프트, 유형, 옵션)`: Claude Code를 헤드리스로 실행해 결과를 Myna 값으로 받습니다. 유형은 JSON Schema로 바뀌어 전달되고, 돌아온 값이 유형과 맞는지 한 번 더 검사합니다.
- `fn 이름(매개변수) -> 유형 by 에이전트 "설명"`: 함수 본문 대신 에이전트가 시그니처와 인자를 보고 결과를 만듭니다. 에이전트는 `claude`나 `codex`입니다.
- `by 에이전트(변수) -> 유형 { 프롬프트 } with {옵션}`: 식 자리에 쓰는 블록입니다. `{ }` 안은 코드가 아니라 에이전트에게 보낼 글이고, 괄호 안에 적은 변수의 값이 함께 넘어갑니다. 변수 목록, 유형, 옵션은 생략할 수 있습니다.
- `codex(프롬프트, 유형, 옵션)`: 같은 방식으로 Codex CLI(`codex exec`)를 부릅니다. 옵션은 `model`, `system`, `dir`, `input`, `sandbox`입니다.
- 옵션: `model`, `dir`(작업 폴더), `tools`(허용 도구), `input`(긴 데이터) 등
- 셸을 거치지 않고 실행하므로 프롬프트에 어떤 글자가 있어도 안전합니다.
- 실행 파일은 환경 변수 `MYNA_CLAUDE`(기본값 `claude`), `MYNA_CODEX`(기본값 `codex`)로 바꿀 수 있습니다.

```myna
fn 감정(리뷰: string) -> "긍정"|"부정"|"중립" by codex
fn 번역(문장: string, 언어: string) -> string by claude {model: "sonnet"}

fn 분석(리뷰들: [string]) -> map {
  let 개수 = len(리뷰들)                          # 로직
  let 불만 = by claude(리뷰들) -> [string] {      # LLM
    리뷰에서 공통 불만을 세 가지로 정리해줘.
  } with {model: "sonnet"}
  return {개수: 개수, 불만: 불만}
}
```

블록 안의 `{ }`는 짝이 맞으면 그대로 쓸 수 있고, 짝이 안 맞는 괄호는 `\{`, `\}`로 씁니다. 앞뒤 빈 줄과 공통 들여쓰기는 지워집니다.

이 기능을 쓰려면 쓰려는 에이전트([Claude Code](https://claude.com/claude-code) 또는 Codex CLI)가 설치되어 있고 로그인되어 있어야 합니다. 설치 없이 시험하려면 가짜 에이전트를 쓰면 됩니다.

```sh
MYNA_CLAUDE=test/mock_claude.py ./myna examples/claude_test.myn
MYNA_CODEX=test/mock_codex.py MYNA_CLAUDE=test/mock_claude.py ./myna examples/codex_test.myn
MYNA_CODEX=test/mock_codex.py MYNA_CLAUDE=test/mock_claude.py ./myna examples/block_test.myn
```

## 언어 요약

- 세미콜론 없는 한 줄 한 문장, `{ }` 블록, 한글 식별자
- `let`, `fn`, `if/else`, `while`, `for x in 범위/리스트/맵/문자열`, `break`, `continue`
- 리스트 `[1, 2]`, 맵 `{이름: "값"}`, 클로저 없는 일급 함수
- 선택적 유형 표기: `int number string bool any list map fn`, `[T]`, `{키: T}`, `"a"|"b"`, `T?`. 적은 곳만 실행 중에 검사합니다.
- 내장 함수: `len push pop remove keys values str num type join split input to_json from_json claude codex` 등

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
