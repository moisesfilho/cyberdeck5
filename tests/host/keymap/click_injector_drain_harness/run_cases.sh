#!/bin/sh
set -u
bin="$1"
rc=0
for case in empty queued zombie inflight clock concurrent normal_stop tiny_budget negative_clock negative_clock_empty wrap_clock max_budget contention teardown registry_full registry_full_recover registry_full_no_false_ack; do
    "./$bin" "$case" || rc=1
done
exit "$rc"
