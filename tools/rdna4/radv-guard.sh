#!/bin/bash
set -euo pipefail
export LC_ALL=C
. "$(dirname "$0")/dep-common.sh"
dep_reject_retired
[ "$#" -eq 3 ] && [ "$1" = verify ] || dep_fail 'usage: radv-guard.sh verify REPO_ROOT LIB'
dep_load_lock "$2/deps/deps.lock"
lib=$3
REQUIRED_SYMBOLS=(
    radv_darwin_set_service_class
    radv_darwin_get_argument_limits_v1
    radv_darwin_buffer_copy
    radv_darwin_buffer_fill
    radv_darwin_buffer_wait
)
dep_check_exports "$lib" "${REQUIRED_SYMBOLS[@]}"
contents=$(strings "$lib") || dep_fail "cannot inspect strings in $lib"
grep -F 'GarnetDriver' <<< "$contents" >/dev/null || dep_fail "missing GarnetDriver in $lib"
if grep -E 'Navi48Bringup|RDNA4Bringup' <<< "$contents" >/dev/null; then
    dep_fail "retired service name in $lib"
fi
dep_verify_rev "$lib" mesa "$MESA_COMMIT" GARNET_ALLOW_STALE_RADV
