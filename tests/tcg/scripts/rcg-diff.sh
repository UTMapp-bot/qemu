#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# rcg-diff.sh COMMAND...: run a test with RCG's gadgets and without, and compare
# what it prints: a hash of the results of each case

set -euo pipefail

want=$(mktemp)
have=$(mktemp)
trap 'rm -f "$want" "$have"' EXIT

args=("$@")
for i in "${!args[@]}"; do
    if [ "${args[$i]}" = -accel ]; then
        accel=$((i + 1))
    fi
done
base=${args[$accel]}

args[$accel]=$base,rcg=off
"${args[@]}" > "$want"
args[$accel]=$base,rcg=on
"${args[@]}" > "$have"

# A test that printed nothing did not run.
[ -s "$want" ]
diff "$want" "$have"
echo "$(wc -l < "$want") cases"
