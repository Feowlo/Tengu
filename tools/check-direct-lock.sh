#!/bin/sh
# The pool's locks with their holder without a CPU (tools/check-direct-lock.c).
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp)
"${CC:-cc}" -O2 -Wall -Wno-unused-function -o "$out" "$here/check-direct-lock.c" -pthread
"$out" && result=0 || result=$?
rm -f "$out"
exit $result
