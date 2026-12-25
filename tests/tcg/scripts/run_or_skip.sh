#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Runs a command.  The test is skipped if QEMU says that something is missing.

if [ $# -lt 2 ]; then
    echo "run_or_skip: 'text of the message' cmd [args]..." 1>&2
    exit 1
fi
message="$1"; shift
output=$("$@" 2>&1)
status=$?
echo "$output"
if echo "$output" | grep -Fq "$message"; then
    exit 77
fi
exit $status
