#!/bin/sh
# Runs the checks. From the repository root:  sh test/check.sh [path to the mynah program]
# Needs node, and python3 for the mock agents.
mynah=${1:-./mynah}
tmp=${TMPDIR:-/tmp}/mynah-check-$$
mkdir -p "$tmp"
trap 'rm -rf "$tmp"' EXIT
bad=0

run() {     # run <name> <text the output must contain> <script> [args...]
  name=$1; want=$2; shift 2
  if "$mynah" --log "$tmp/log" "$@" > "$tmp/out" 2>&1 && grep -q "$want" "$tmp/out" && ! grep -q FAILED "$tmp/out"; then
    echo "ok      $name"
  else
    echo "FAILED  $name"; sed 's/^/        /' "$tmp/out"; bad=1
  fi
}

"$mynah" --version || bad=1
run "language"      "elapsed"        examples/demo.myn
run "features"      ""               examples/features.myn
run "types"         ""               examples/types.myn
run "free"          ""               examples/free_test.myn
run "agents"        "failed: 0"      test/args_test.myn

run "mock claude"   "report card"    examples/sample.myn term1
run "async"         "done"           examples/async_test.myn
run "async, gc"     "done"           --gc-stress examples/async_test.myn
run "agent kinds"   ""               examples/agent_test.myn

case $(uname -s) in
  MINGW*|MSYS*|CYGWIN*)
    run "batch file"  "failed: 0"    test/args_test.myn batch
    run "npm shim"    "failed: 0"    test/args_test.myn shim
    ;;
esac

# a program that does not exist is an error, not a crash
printf 'agent x = cli {cmd: "no-such-program-here"}\nprint(ask() /* hi */)\n' > "$tmp/missing.myn"
"$mynah" --log "$tmp/log" "$tmp/missing.myn" > "$tmp/out" 2>&1
if [ $? -ne 0 ] && grep -q "cannot run: no-such-program-here" "$tmp/out"; then
  echo "ok      missing program"
else
  echo "FAILED  missing program"; sed 's/^/        /' "$tmp/out"; bad=1
fi

# input(): an empty line is "", the last line counts without a line break, and the end of input is nil
input_case() {     # input_case <name> <printf format of the input> <expected output, lines joined with |>
  printf "$2" | "$mynah" --log "$tmp/log" test/input_test.myn > "$tmp/out" 2>&1
  got=$(tr -d '\r' < "$tmp/out" | tr '\n' '|')
  if [ "$got" = "$3|" ]; then
    echo "ok      input: $1"
  else
    echo "FAILED  input: $1"; echo "        expected: $3|"; echo "        got:      $got"; bad=1
  fi
}
input_case "empty line"      'a\n\nb\n'  '[a]|[]|[b]|lines: 3|again: nil'
input_case "no last newline" 'a\nb'      '[a]|[b]|lines: 2|again: nil'
input_case "empty input"     ''          'lines: 0|again: nil'
input_case "CRLF"            'a\r\n\r\n' '[a]|[]|lines: 2|again: nil'

exit $bad
