#!/bin/bash
# Usage: check-result.sh MTR_EXIT_CODE MTR_OUTPUT_FILE
# Exits 0 if mtr passed, or if it failed only because of tests that
# passed on the last retry. Otherwise exits with MTR_EXIT_CODE.

rc=$1
out=$2

[ "$rc" -eq 0 ] && exit 0

if ! grep -q '^Completed: Failed ' "$out" ||
   [ "$(grep -c '^mysql-test-run: \*\*\* ERROR: ' "$out")" -ne 1 ] ||
   ! grep -q '^mysql-test-run: \*\*\* ERROR: there were failing test cases$' "$out" ||
   grep -q -e '^Errors/warnings were found in logfiles' \
           -e 'WARNING: Check myqltest warnings' "$out"; then
  exit "$rc"
fi

# Last result of each test. Test names include combinations.
results=$(awk '
  /^[^ ]+\.[^ ]+ / && match($0, /\[ (pass|fail|retry-pass|retry-fail) \]/) {
    t = substr($0, 1, RSTART - 1)
    sub(/ +(w[0-9]+ +)?$/, "", t)
    st = substr($0, RSTART + 2, RLENGTH - 4)
    if (st ~ /fail/) failed[t] = 1
    last[t] = st
  }
  END {
    for (t in failed) print (last[t] == "retry-pass" ? "flaky " : "fail ") t
  }' "$out")

if [ -z "$results" ] || grep -q '^fail ' <<< "$results"; then
  exit "$rc"
fi

while read -r _ t; do
  echo "::warning::$t failed and then passed on retry"
done <<< "$results"
exit 0
