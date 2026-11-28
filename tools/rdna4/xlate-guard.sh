#!/bin/bash
set -euo pipefail
export LC_ALL=C
. "$(dirname "$0")/dep-common.sh"
dep_reject_retired
[ "$#" -eq 3 ] && [ "$1" = verify ] || dep_fail 'usage: xlate-guard.sh verify REPO_ROOT LIB'
dep_load_lock "$2/deps/deps.lock"
lib=$3
REQUIRED_SYMBOLS=(
    garnetx_abi_version
    garnetx_free
    garnetx_translate
    garnetx_translate_linked
    garnetx_lower_argument_resources
    garnetx_translate_with_capabilities
    garnetx_translate_linked_with_capabilities
    garnetx_lower_argument_resources_with_capabilities
    garnetx_lower_icb_stage
    garnetx_detect_stage
    garnetx_list_exported_symbols
    garnetx_translate_linked_libraries
    garnetx_translate_stage3
)
dep_check_exports "$lib" "${REQUIRED_SYMBOLS[@]}"
dep_verify_rev "$lib" metal2vulkan "$M2V_COMMIT" GARNET_ALLOW_STALE_XLATE
