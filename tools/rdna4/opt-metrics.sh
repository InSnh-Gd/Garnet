#!/usr/bin/env bash
# Shared optimization policy and build metrics helper for Garnet userspace builds.
# Compatible with both Bash 3.2 and zsh (sourced by build-xlate.sh, build-radv.sh,
# build-native-tools.sh, and src/garnet-metal/build.sh).

garnet_opt_is_baseline() {
    [ "${GARNET_OPT_BASELINE:-0}" = "1" ]
}

garnet_opt_host_ram_gib() {
    if [ -n "${GARNET_HOST_RAM_GIB:-}" ]; then
        printf '%s\n' "${GARNET_HOST_RAM_GIB}"
        return 0
    fi
    if [ "$(uname -s)" = "Darwin" ]; then
        local bytes
        bytes=$(sysctl -n hw.memsize 2>/dev/null || echo 0)
        awk -v b="${bytes:-0}" 'BEGIN { printf "%d\n", int(b / 1073741824) }'
    elif [ -r /proc/meminfo ]; then
        awk '/^MemTotal:/ { printf "%d\n", int($2 / 1048576); exit }' /proc/meminfo
    else
        printf '0\n'
    fi
}

garnet_opt_resolve_lto_mode() {
    local requested="${1:-thin}"
    if garnet_opt_is_baseline; then
        printf 'off\n'
        return 0
    fi
    case "${requested}" in
        thin|off)
            printf '%s\n' "${requested}"
            ;;
        fat)
            local ram_gib
            ram_gib=$(garnet_opt_host_ram_gib)
            if [ "${ram_gib:-0}" -gt 0 ] && [ "${ram_gib}" -lt 24 ]; then
                printf '[opt-metrics] WARNING: host RAM %s GiB < 24 GiB; capping GARNET_LTO_MODE=fat to thin\n' \
                    "${ram_gib}" >&2
                printf 'thin\n'
            else
                printf 'fat\n'
            fi
            ;;
        *)
            printf 'opt-metrics.sh: invalid GARNET_LTO_MODE=%s (expected thin|fat|off)\n' \
                "${requested}" >&2
            return 1
            ;;
    esac
}

garnet_opt_lto_threads() {
    local requested="${1:-4}"
    if [ -n "${GARNET_LTO_THREADS:-}" ]; then
        printf '%s\n' "${GARNET_LTO_THREADS}"
        return 0
    fi
    local ram_gib
    ram_gib=$(garnet_opt_host_ram_gib)
    if [ "${ram_gib:-0}" -gt 0 ] && [ "${ram_gib}" -lt 24 ] && [ "${requested}" -gt 4 ]; then
        printf '4\n'
    else
        printf '%s\n' "${requested}"
    fi
}

# Run a build/link external command while capturing peak RSS on macOS (/usr/bin/time -l).
# Note: macOS BSD /usr/bin/time has no -o flag and cannot exec shell functions; pass an
# external executable (e.g. clang or env ...) and capture BSD time's stderr directly.
# Sets GARNET_OPT_LAST_PEAK_RSS_MIB in the caller's environment.
GARNET_OPT_LAST_PEAK_RSS_MIB=0
garnet_opt_run_timed() {
    local label="$1"
    shift
    GARNET_OPT_LAST_PEAK_RSS_MIB=0
    local time_bin="${GARNET_OPT_TIME_BIN:-/usr/bin/time}"
    if { [ "$(uname -s)" = "Darwin" ] || [ -n "${GARNET_OPT_TIME_BIN:-}" ]; } && [ -x "${time_bin}" ]; then
        local tlog rss_bytes rc=0
        tlog=$(mktemp "${TMPDIR:-/tmp}/garnet-opt-time.XXXXXX")
        "${time_bin}" -l "$@" 2> "${tlog}" || rc=$?
        cat "${tlog}" >&2
        rss_bytes=$(awk '/maximum resident set size/ { print $1; exit }' "${tlog}" 2>/dev/null || echo 0)
        rm -f "${tlog}"
        if [ -n "${rss_bytes}" ] && [ "${rss_bytes}" -gt 0 ] 2>/dev/null; then
            GARNET_OPT_LAST_PEAK_RSS_MIB=$(( (rss_bytes + 1048575) / 1048576 ))
        fi
        if [ -n "${GARNET_LTO_MAX_RSS_MIB:-}" ] && \
           [ "${GARNET_OPT_LAST_PEAK_RSS_MIB}" -gt "${GARNET_LTO_MAX_RSS_MIB}" ] 2>/dev/null; then
            printf '[opt-metrics] WARNING: target=%s peak_rss_mib=%s exceeds GARNET_LTO_MAX_RSS_MIB=%s\n' \
                "${label}" "${GARNET_OPT_LAST_PEAK_RSS_MIB}" "${GARNET_LTO_MAX_RSS_MIB}" >&2
        fi
        return "${rc}"
    fi
    "$@"
}

garnet_opt_report_binary() {
    local label="$1" bin="$2" lto_mode="${3:-none}" pgo_mode="${4:-off}"
    local baseline_flag=0 file_bytes=0 text_bytes=0 data_bytes=0 data_dirty_bytes=0
    if garnet_opt_is_baseline; then
        baseline_flag=1
    fi
    if [ -f "${bin}" ]; then
        if [ "$(uname -s)" = "Darwin" ]; then
            file_bytes=$(stat -f%z "${bin}" 2>/dev/null || echo 0)
            if command -v size >/dev/null 2>&1; then
                local size_out
                size_out=$(size -m "${bin}" 2>/dev/null || true)
                text_bytes=$(printf '%s\n' "${size_out}" | awk '/^Segment __TEXT:/ { print $3; exit }')
                data_bytes=$(printf '%s\n' "${size_out}" | awk '/^Segment __DATA:/ { print $3; exit }')
                data_dirty_bytes=$(printf '%s\n' "${size_out}" | awk '/^Segment __DATA_DIRTY:/ { print $3; exit }')
                text_bytes=${text_bytes:-0}
                data_bytes=${data_bytes:-0}
                data_dirty_bytes=${data_dirty_bytes:-0}
            fi
        else
            file_bytes=$(stat -c%s "${bin}" 2>/dev/null || echo 0)
        fi
    fi
    printf '[opt-metrics] target=%s baseline=%s lto=%s pgo=%s file_bytes=%s text_bytes=%s data_bytes=%s data_dirty_bytes=%s peak_rss_mib=%s\n' \
        "${label}" "${baseline_flag}" "${lto_mode}" "${pgo_mode}" \
        "${file_bytes}" "${text_bytes}" "${data_bytes}" "${data_dirty_bytes}" \
        "${GARNET_OPT_LAST_PEAK_RSS_MIB:-0}" >&2

    if [ -n "${GARNET_OPT_BASELINE_TEXT_BYTES:-}" ] && \
       [ "${GARNET_OPT_BASELINE_TEXT_BYTES}" -gt 0 ] 2>/dev/null && \
       [ "${text_bytes}" -gt 0 ] 2>/dev/null; then
        local limit_bytes
        limit_bytes=$(( (GARNET_OPT_BASELINE_TEXT_BYTES * 115) / 100 ))
        if [ "${text_bytes}" -gt "${limit_bytes}" ]; then
            printf '[opt-metrics] WARNING: target=%s __TEXT=%s bytes exceeds +15%% threshold (%s bytes over baseline %s)\n' \
                "${label}" "${text_bytes}" "${limit_bytes}" "${GARNET_OPT_BASELINE_TEXT_BYTES}" >&2
        fi
    fi
}
