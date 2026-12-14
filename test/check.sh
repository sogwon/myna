#!/bin/sh
# Runs the checks. From the repository root:  sh test/check.sh [path to the myna program]
# Needs node, and python3 for the mock agents.
myna=${1:-./myna}
tmp=${TMPDIR:-/tmp}/myna-check-$$
mkdir -p "$tmp"
trap 'rm -rf "$tmp"' EXIT
bad=0

run() {     # run <name> <text the output must contain> <script> [args...]
  name=$1; want=$2; shift 2
  if "$myna" --log "$tmp/log" "$@" > "$tmp/out" 2>&1 && grep -q "$want" "$tmp/out" && ! grep -q FAILED "$tmp/out"; then
    echo "ok      $name"
  else
    echo "FAILED  $name"; sed 's/^/        /' "$tmp/out"; bad=1
  fi
}

"$myna" --version || bad=1
run "language"      "elapsed"        examples/demo.myn
run "features"      ""               examples/features.myn
run "types"         ""               examples/types.myn
run "free"          ""               examples/free_test.myn
run "agents"        "failed: 0"      test/args_test.myn

run "mock claude"   "report card"    examples/sample.myn term1
run "async"         "done"           examples/async_test.myn
run "async, gc"     "done"           --gc-stress examples/async_test.myn

case $(uname -s) in
  MINGW*|MSYS*|CYGWIN*)
    run "batch file"  "failed: 0"    test/args_test.myn batch
    run "npm shim"    "failed: 0"    test/args_test.myn shim
    ;;
  *)
    run "agent kinds" ""             examples/agent_test.myn      # uses /tmp
    ;;
esac

# a program that does not exist is an error, not a crash
printf 'agent x = cli {cmd: "no-such-program-here"}\nprint(ask() /* hi */)\n' > "$tmp/missing.myn"
"$myna" --log "$tmp/log" "$tmp/missing.myn" > "$tmp/out" 2>&1
if [ $? -ne 0 ] && grep -q "cannot run: no-such-program-here" "$tmp/out"; then
  echo "ok      missing program"
else
  echo "FAILED  missing program"; sed 's/^/        /' "$tmp/out"; bad=1
fi

exit $bad
