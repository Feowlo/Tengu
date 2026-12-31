#!/bin/sh
# nvn_spirv_pack.h gives back what it was given (tools/check-spirv-pack.c); more modules as arguments.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp)
"${CC:-cc}" -O1 -g -Wall -Wextra -fsanitize=address,undefined -o "$out" "$here/check-spirv-pack.c"
"$out" "$@" && result=0 || result=$?
rm -f "$out"
exit $result
