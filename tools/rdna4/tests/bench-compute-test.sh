#!/usr/bin/env bash
set -euo pipefail

tests=$(cd "$(dirname "$0")" && pwd -P)
repo=$(cd "$tests/../../.." && pwd -P)
script_src=${1:-$tests/../bench-compute.sh}
scratch_root=${TMPDIR:-$repo/temp/scratch}
mkdir -p "$scratch_root"
work=$(mktemp -d "${scratch_root%/}/garnet-bench-compute-test.XXXXXXXX")
trap 'rm -rf "$work"' EXIT

bash -n "$script_src"

# Build an isolated fake repo tree so logs land inside $work rather than the real repo.
fake_repo="$work/repo"
mkdir -p "$fake_repo/tools/rdna4" "$fake_repo/src/garnet-fx/tests" "$work/stubs" "$work/artifacts/spv"
cp "$script_src" "$fake_repo/tools/rdna4/bench-compute.sh"
cp "$repo/tools/rdna4/radv-app.sh" "$fake_repo/tools/rdna4/radv-app.sh"
printf '/* fixture */\n' > "$fake_repo/src/garnet-fx/tests/test-wmma-perf.c"
printf 'spv' > "$work/artifacts/spv/wmma-peak-i8.spv"
chmod +x "$fake_repo/tools/rdna4/bench-compute.sh" "$fake_repo/tools/rdna4/radv-app.sh"
bench="$fake_repo/tools/rdna4/bench-compute.sh"

# Stub ssh and rsync that log invocations and stdin payloads without network access.
cat > "$work/stubs/ssh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
log_dir="${STUB_LOG_DIR:?}"
seq_file="$log_dir/seq"
n=0
[ -f "$seq_file" ] && n=$(cat "$seq_file")
n=$((n + 1))
echo "$n" > "$seq_file"
printf 'SSH[%d]: %s\n' "$n" "$*" >> "$log_dir/calls.log"
payload=""
if [ ! -t 0 ]; then
    payload=$(cat)
    printf '%s\n' "$payload" > "$log_dir/ssh-${n}.stdin"
fi
if [ -n "${STUB_FAIL_SUITE:-}" ]; then
    case "$*" in
        *"SUITE='$STUB_FAIL_SUITE'"*) exit 1 ;;
    esac
fi
exit 0
EOF

cat > "$work/stubs/rsync" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
log_dir="${STUB_LOG_DIR:?}"
printf 'RSYNC: %s\n' "$*" >> "$log_dir/calls.log"
# If pulling results into a local output directory, drop a marker file.
last="${@: -1}"
if [ -d "$last" ]; then
    printf 'pulled\n' > "$last/pulled.marker"
fi
exit 0
EOF
chmod +x "$work/stubs/ssh" "$work/stubs/rsync"

run_stubbed() {
    local log_dir=$1
    shift
    mkdir -p "$log_dir"
    PATH="$work/stubs:$PATH" STUB_LOG_DIR="$log_dir" "$@"
}

# 1. Help exits 0 without touching ssh.
help_log="$work/case-help"
run_stubbed "$help_log" bash "$bench" --help >/dev/null
[ ! -f "$help_log/calls.log" ]

# 2. Missing args, unknown option, bad label, and unknown suite fail with code 2 and zero ssh calls.
for bad_case in \
    "" \
    "../escape --host user@example.invalid" \
    "oklbl --host user@example.invalid --unknown-flag" \
    "oklbl --host user@example.invalid --suite peak,bogus"; do
    bad_log="$work/case-bad-$(printf '%s' "$bad_case" | tr ' /.' '___')"
    set +e
    # shellcheck disable=SC2086
    run_stubbed "$bad_log" env -u GARNET_TEST_HOST bash "$bench" $bad_case >/dev/null 2>&1
    rc=$?
    set -e
    [ "$rc" -eq 2 ]
    [ ! -f "$bad_log/calls.log" ]
done

# 3. Fail closed when neither --host nor GARNET_TEST_HOST is set.
nohost_log="$work/case-nohost"
set +e
run_stubbed "$nohost_log" env -u GARNET_TEST_HOST bash "$bench" s0 >/dev/null 2>"$work/nohost.err"
rc=$?
set -e
[ "$rc" -eq 2 ]
[ ! -f "$nohost_log/calls.log" ]
grep -Fq "GARNET_TEST_HOST" "$work/nohost.err"

# 4. Suite ordering, GARNET_TEST_HOST fallback, TMPDIR isolation, telemetry start, rsync pull, and cleanup trap.
order_log="$work/case-order"
run_stubbed "$order_log" env GARNET_TEST_HOST="tester@example.invalid" \
    bash "$bench" s0 --suite lat,peak,gemm --artifacts "$work/artifacts" --key "$work/fake-key" >/dev/null

# Verify suite commands ran strictly in the requested order: lat -> peak -> gemm.
observed_order=$(awk '
    match($0, /SUITE='\''[a-z0-9]+'\''/) {
        s = substr($0, RSTART + 7, RLENGTH - 8)
        print s
    }
' "$order_log/calls.log")
expected_order=$(printf 'lat\npeak\ngemm')
[ "$observed_order" = "$expected_order" ]

# Verify host and key were forwarded, telemetry started, TMPDIR stayed in compute-s0, and cleanup restored auto.
grep -Fq "tester@example.invalid" "$order_log/calls.log"
grep -Fq -- "-i $work/fake-key" "$order_log/calls.log"
grep -Fq "rdna4-build/compute-s0" "$order_log/calls.log"
grep -Fq "telemetry --hz 50 --pmfw-hz 4" "$order_log"/ssh-*.stdin
grep -Fq 'export TMPDIR="$RDIR/tmp"' "$order_log"/ssh-*.stdin
grep -Fq "compute-profile auto" "$order_log"/ssh-*.stdin

# Verify results pulled to logs/rdna4-compute-perf/<date>-s0/.
date_utc=$(date -u +%Y%m%d)
[ -f "$fake_repo/logs/rdna4-compute-perf/${date_utc}-s0/pulled.marker" ]

# Verify script never touches /Users/Shared/RDNA4HardwareTest for writes or loads kexts.
if grep -En 'kextload|kmutil|kextutil|/Users/Shared/RDNA4HardwareTest' "$bench" | grep -Ev '^[0-9]+:#'; then
    echo "FAIL: forbidden kext or RDNA4HardwareTest command in bench-compute.sh" >&2
    exit 1
fi

# 5. Exit trap cleanup runs even when a suite fails mid-run (kills telemetry + restores compute-profile auto).
trap_log="$work/case-trap"
set +e
STUB_FAIL_SUITE="peak" run_stubbed "$trap_log" \
    bash "$bench" failcase --host "override@example.invalid" --suite lat,peak,gemm >/dev/null 2>&1
rc=$?
set -e
[ "$rc" -ne 0 ]

# Suite gemm must NOT have run after peak failed.
trap_suites=$(awk '
    match($0, /SUITE='\''[a-z0-9]+'\''/) {
        s = substr($0, RSTART + 7, RLENGTH - 8)
        print s
    }
' "$trap_log/calls.log")
[ "$trap_suites" = "$(printf 'lat\npeak')" ]

# Last SSH call must be the cleanup trap killing telemetry.pid and restoring compute-profile auto.
last_seq=$(cat "$trap_log/seq")
grep -Fq 'telemetry.pid' "$trap_log/ssh-${last_seq}.stdin"
grep -Fq 'compute-profile auto' "$trap_log/ssh-${last_seq}.stdin"

printf 'BENCH_COMPUTE_PASS cases=5\n'
