#!/usr/bin/env bash
set -euo pipefail

ignis=${1:-./build/ignis}
if [[ ! -x "$ignis" ]]; then
    echo "Build Ignis first, or pass the path to its executable." >&2
    exit 1
fi

data=$(mktemp -d)
trap 'rm -rf -- "$data"' EXIT

"$ignis" "$data" put planet Saturn
value=$("$ignis" "$data" get planet)
test "$value" = Saturn
printf 'Reopened from the write log: %s\n' "$value"

"$ignis" "$data" put planet Jupiter
"$ignis" "$data" flush
value=$("$ignis" "$data" get planet)
test "$value" = Jupiter
printf 'Reopened after flushing an overwrite: %s\n' "$value"

"$ignis" "$data" delete planet
"$ignis" "$data" flush
status=0
"$ignis" "$data" get planet >"$data/demo-stdout" 2>"$data/demo-stderr" || status=$?
test "$status" -eq 2
test ! -s "$data/demo-stdout"
grep -Fxq 'Key not found' "$data/demo-stderr"
printf 'Reopened after deletion: key not found\n'
