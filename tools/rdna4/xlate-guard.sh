#!/bin/bash
set -euo pipefail
export LC_ALL=C
. "$(dirname "$0")/dep-common.sh"
dep_reject_retired
abi=${GARNET_XLATE_V4:-0}
if [ "$abi" = 1 ]; then abi=4; else abi=3; fi
[ "$#" -ge 1 ] && [ "$1" = verify ] || dep_fail 'usage: xlate-guard.sh verify [--abi 3|4] REPO_ROOT LIB'
shift
if [ "$#" -ge 2 ] && [ "$1" = --abi ]; then
    abi=$2
    shift 2
fi
[ "$#" -eq 2 ] || dep_fail 'usage: xlate-guard.sh verify [--abi 3|4] REPO_ROOT LIB'
dep_load_lock "$1/deps/deps.lock"
lib=$2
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
REQUIRED_SYMBOLS_V4=(
    garnetx_abi_version
    garnetx_free
    garnetx_v4_profile_fingerprint
    garnetx_v4_inspect_air
    garnetx_v4_translate_stage
    garnetx_v4_translate_render
    garnetx_v4_specialize_spirv
    garnetx_v4_texture_word
    garnetx_v4_sampler_word
)
case "$abi" in
    3) dep_check_exports "$lib" "${REQUIRED_SYMBOLS[@]}" ;;
    4) dep_check_exports "$lib" "${REQUIRED_SYMBOLS_V4[@]}" ;;
    *) dep_fail "unsupported translator ABI version: $abi" ;;
esac
dep_verify_rev "$lib" metal2vulkan "$M2V_COMMIT" GARNET_ALLOW_STALE_XLATE
