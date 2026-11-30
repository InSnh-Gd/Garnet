#!/bin/bash
set -euo pipefail
umask 077
export LC_ALL=C COPYFILE_DISABLE=1

if [[ $# -gt 1 || ${1:-} == -h || ${1:-} == --help ]]; then
    printf 'Usage: /bin/bash %s [output-directory]\n' "$0"
    printf 'Run on macOS after reproducing the issue. Collects the last 60 minutes and saves to the Desktop by default.\n'
    if [[ $# -gt 1 ]]; then exit 2; fi
    exit 0
fi

tool_root=${GARNET_TEST_ROOT:-}
case "$tool_root" in
    '') export PATH=/usr/bin:/bin:/usr/sbin:/sbin ;;
    /*) ;;
    *) exit 2 ;;
esac
if [[ $("$tool_root/usr/bin/uname" -s) != Darwin ]]; then
    printf 'Run this collector on the Mac where the issue occurred.\n' >&2
    exit 1
fi

destination=${1:-$HOME/Desktop}
case "$destination" in /*) ;; *) destination="$PWD/$destination" ;; esac
mkdir -p "$destination"
stage=$(mktemp -d "$destination/.garnet-app-diagnostics.XXXXXXXX")
trap 'rm -rf "$stage"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP

stamp=$("$tool_root/bin/date" -u '+%Y%m%dT%H%M%SZ')
cutoff=$("$tool_root/bin/date" -u -v-60M '+%Y%m%d%H%M.%S')
TZ=UTC0 touch -t "$cutoff" "$stage/cutoff"
summary="$stage/capture-summary.txt"
{
    printf 'captured_utc=%s\nwindow_minutes=60\nlocal_time=' "$stamp"
    "$tool_root/bin/date" '+%Y-%m-%d %H:%M:%S %z'
    "$tool_root/usr/bin/sw_vers"
} > "$summary"

manifest="$tool_root/Library/Application Support/Garnet/native/MANIFEST.txt"
if [[ -f "$manifest" && ! -L "$manifest" && -r "$manifest" ]]; then
    awk -F= '$1 ~ /^(GARNET_VERSION|REPOSITORY_HEAD|BUILD_UTC)$/ {print}' "$manifest" >> "$summary"
fi

predicate='process BEGINSWITH[c] "Discord" OR process == "Spotlight" OR process == "Weather" OR process == "coreaudiod" OR process == "ReportCrash" OR (process == "tccd" AND eventMessage CONTAINS[c] "microphone") OR eventMessage CONTAINS[c] "Discord" OR eventMessage CONTAINS[c] "Spotlight" OR eventMessage CONTAINS[c] "com.apple.weather" OR eventMessage CONTAINS "GarnetMetal:" OR (process == "kernel" AND eventMessage CONTAINS "Garnet:")'
log_status=0
"$tool_root/usr/bin/log" show --last 60m --style compact --info --predicate "$predicate" \
    > "$stage/unified.log" 2> "$stage/unified.stderr" || log_status=$?
printf 'log_exit=%s\n' "$log_status" >> "$summary"
if [[ $log_status -ne 0 ]]; then
    printf 'Could not read the full unified log. Details are in unified.stderr.\n' >&2
fi

mkdir "$stage/reports"
shopt -s nullglob
report_count=0
for scope in user system; do
    case "$scope" in
        user) report_dir="$tool_root$HOME/Library/Logs/DiagnosticReports" ;;
        system) report_dir="$tool_root/Library/Logs/DiagnosticReports" ;;
    esac
    [[ -d "$report_dir" && ! -L "$report_dir" ]] || continue
    for suffix in '' /Retired; do
        source_dir="$report_dir$suffix"
        [[ -d "$source_dir" && ! -L "$source_dir" ]] || continue
        for report in "$source_dir"/{Discord,Spotlight,Weather}*.{ips,crash}; do
            [[ -f "$report" && ! -L "$report" && "$report" -nt "$stage/cutoff" ]] || continue
            target_dir="$stage/reports/$scope$suffix"
            mkdir -p "$target_dir"
            target="$target_dir/${report##*/}"
            if cp -P "$report" "$target" && [[ -f "$target" && ! -L "$target" ]]; then
                report_count=$((report_count + 1))
            else
                rm -f "$target"
                printf 'report_copy_failed=%s%s/%s\n' "$scope" "$suffix" "${report##*/}" >> "$summary"
            fi
        done
    done
done
printf 'reports_copied=%s\n' "$report_count" >> "$summary"
if [[ $report_count -eq 0 ]]; then
    printf 'No matching crash reports found in the last 60 minutes.\n' >&2
fi

archive="$destination/garnet-app-diagnostics-$stamp-${stage##*.}.tar.gz"
tar -czf "$stage/bundle.tar.gz" -C "$stage" capture-summary.txt unified.log unified.stderr reports
ln "$stage/bundle.tar.gz" "$archive"
printf '%s\n' "$archive"
