#!/usr/bin/env bash
# Repeat Windows test suites with optional second-chance exception capture.
set -uo pipefail

DEFAULT_SUITES="repro_lsp_ordered_local doc_mentions_cost py_lsp_stress extraction_imports rust_lsp c_lsp_b java_lsp"
SUITES="$DEFAULT_SUITES"
JOBS=4 MINUTES=30 ITERATIONS=0 PER_TIMEOUT=120 STOP_AFTER=3 OUT="" CAPTURE=0 DRY_RUN=0

usage() {
    cat <<'USAGE'
Usage: scripts/ci/windows-crash-repro.sh [options]
  --suites "suite ..."       Suites (default: reported suites)
  --minutes N                 Overall duration in minutes (default: 30)
  --iterations N              Optional pass limit (default: run until duration)
  --jobs N                    Concurrent suite processes (default: 4)
  --timeout SECONDS           Per-run timeout (default: 120)
  --capture                   Capture second-chance exceptions and minidumps
  --stop-after N              Stop launching after N captured crashes (default: 3)
  --output DIR                Evidence directory
  --dry-run                   Validate arguments and print launch plan
USAGE
}
while (($#)); do
    case "$1" in
        --suites) SUITES="${2:?missing suites}"; shift 2 ;;
        --minutes) MINUTES="${2:?missing minutes}"; shift 2 ;;
        --iterations) ITERATIONS="${2:?missing iterations}"; shift 2 ;;
        --jobs) JOBS="${2:?missing jobs}"; shift 2 ;;
        --timeout) PER_TIMEOUT="${2:?missing timeout}"; shift 2 ;;
        --stop-after) STOP_AFTER="${2:?missing crash limit}"; shift 2 ;;
        --output) OUT="${2:?missing output directory}"; shift 2 ;;
        --capture) CAPTURE=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done
for n in "$MINUTES" "$JOBS" "$PER_TIMEOUT" "$STOP_AFTER"; do
    [[ "$n" =~ ^[1-9][0-9]*$ ]] || { echo "expected positive integer, got: $n" >&2; exit 2; }
done
[[ "$ITERATIONS" == 0 || "$ITERATIONS" =~ ^[1-9][0-9]*$ ]] || { echo "iterations must be 0 or a positive integer" >&2; exit 2; }
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
RUNNER="${CBM_TEST_RUNNER:-$ROOT/build/c/test-runner}"
OUT="${OUT:-$ROOT/windows-crash-repro-$(date +%Y%m%d-%H%M%S)}"
read -r -a SUITE_LIST <<< "$SUITES"
((${#SUITE_LIST[@]})) || { echo "suite list is empty" >&2; exit 2; }
declare -A seen_suites=()
for suite in "${SUITE_LIST[@]}"; do
    [[ "$suite" =~ ^[a-z0-9_]+$ ]] || { echo "invalid suite name: $suite" >&2; exit 2; }
    [[ -z "${seen_suites[$suite]:-}" ]] || { echo "duplicate suite: $suite" >&2; exit 2; }
    seen_suites[$suite]=1
done
if ((DRY_RUN)); then
    printf 'runner=%s mode=%s jobs=%s minutes=%s iterations=%s timeout=%ss stop_after=%s\n' "$RUNNER" "$([[ $CAPTURE == 1 ]] && echo capture || echo plain)" "$JOBS" "$MINUTES" "$ITERATIONS" "$PER_TIMEOUT" "$STOP_AFTER"
    printf 'queue: repeat [%s] continuously; keep up to %s children active\n' "${SUITE_LIST[*]}" "$JOBS"
    ((CAPTURE)) && printf 'capture helper build: clang -std=c11 -O2 -Wall -Wextra -Werror -municode scripts/ci/windows-crash-capture.c -o %s/windows-crash-capture.exe -ldbghelp\n' "$OUT"
    exit 0
fi
command -v timeout >/dev/null 2>&1 || { echo "GNU timeout is required (MSYS2 coreutils)" >&2; exit 2; }
[[ -x "$RUNNER" ]] || { echo "built test runner not executable: $RUNNER" >&2; exit 2; }
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
RUN_DIR="$OUT/run-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$RUN_DIR" "$RUN_DIR/captures" "$RUN_DIR/tmp"
OUT="$RUN_DIR"
cd "$ROOT"
HELPER="$OUT/windows-crash-capture.exe"
if ((CAPTURE)); then
    command -v clang >/dev/null 2>&1 || { echo "clang is required to build capture helper" >&2; exit 2; }
    command -v llvm-symbolizer >/dev/null 2>&1 || { echo "llvm-symbolizer is required (MSYS2 llvm-tools)" >&2; exit 2; }
    clang -std=c11 -O2 -Wall -Wextra -Werror -municode scripts/ci/windows-crash-capture.c -o "$HELPER" -ldbghelp || exit 2
fi
START=$(date +%s); DEADLINE=$((START + MINUTES * 60))
RESULTS="$OUT/results.tsv"
printf 'iteration\tsuite\tmode\texit_code\tseconds\tlog\tevidence\n' > "$RESULTS"
declare -A active=()
next_iteration=1 next_suite=0 crashes=0 launch_done=0 harness_errors=0

record_result() {
    local result_file="$1"
    [[ -f "$result_file" ]] && cat "$result_file" >> "$RESULTS"
    rm -f "$result_file"
}

run_one() {
    local iteration="$1" suite="$2" begin end rc evidence="-"
    local id="iter-${iteration}-${suite}"
    local tmpdir="$OUT/tmp/$id" log="$OUT/$id.log" result="$OUT/results/$id.tsv"
    local win_tmp="$tmpdir"
    mkdir -p "$tmpdir" "$OUT/results"
    command -v cygpath >/dev/null 2>&1 && win_tmp="$(cygpath -w "$tmpdir")"
    begin=$(date +%s)
    local -a env_args=("TMPDIR=$tmpdir" "TMP=$win_tmp" "TEMP=$win_tmp" "LOCALAPPDATA=$win_tmp")
    if [[ -z "${CBM_WORKERS:-}" && ! " $suite " =~ [[:space:]](system_info|platform|worker_pool|parallel)[[:space:]] ]]; then env_args+=("CBM_WORKERS=2"); fi
    if ((CAPTURE)); then
        local prefix="$OUT/captures/$id"
        timeout --signal=TERM --kill-after=3 "$((PER_TIMEOUT + 10))" env "${env_args[@]}" "$HELPER" --timeout-ms "$((PER_TIMEOUT * 1000))" --prefix "$prefix" -- "$RUNNER" "$suite" >"$log" 2>&1
        local helper_rc=$?
        if [[ -f "$prefix.exit" ]]; then
            rc="$(<"$prefix.exit")"
        else
            # The helper did not run the suite at all: a harness fault, not a test result.
            rc="harness:$helper_rc"
        fi
        if [[ -f "$prefix.txt" ]]; then
            evidence="$prefix.txt $prefix.dmp"
            : > "$prefix.crash"
            local offsets="$OUT/results/$id.offsets" symbols="$prefix.symbols.txt"
            awk 'tolower($0) ~ /test-runner\.exe\+0x/ {s=$0; sub(/^.*test-runner\.exe\+0x/, "", s); sub(/[[:space:]].*$/, "", s); print "0x" s}' "$prefix.txt" > "$offsets"
            { echo "Symbolized test-runner.exe offsets (RVA from module+offset; image base removed by StackWalk64):"; while read -r off; do [[ -z "$off" ]] || llvm-symbolizer --relative-address --obj="$RUNNER" --functions=linkage --demangle "$off"; done < "$offsets"; } > "$symbols"
            evidence="$evidence $symbols"
        fi
    else
        # Python's Windows subprocess returncode comes from GetExitCodeProcess,
        # preserving unsigned NTSTATUS values that MSYS bash truncates.
        python3 - "$RUNNER" "$suite" "$PER_TIMEOUT" "$log" "$result.rc" "${env_args[@]}" <<'PY'
import os, subprocess, sys
runner, suite, timeout_s, log_path, rc_path = sys.argv[1:6]
env = os.environ.copy()
for item in sys.argv[6:]:
    k, v = item.split("=", 1)
    env[k] = v
with open(log_path, "wb") as out:
    p = subprocess.Popen([runner, suite], stdout=out, stderr=subprocess.STDOUT, env=env)
    try:
        rc = p.wait(timeout=int(timeout_s))
    except subprocess.TimeoutExpired:
        p.kill()
        rc = p.wait()
with open(rc_path, "w", encoding="ascii") as f:
    f.write(str(rc) + "\n")
PY
        if [[ -f "$result.rc" ]]; then rc="$(<"$result.rc")"; rm -f "$result.rc"; else rc=2; fi
    fi
    end=$(date +%s)
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$iteration" "$suite" "$([[ $CAPTURE == 1 ]] && echo capture || echo plain)" "$rc" "$((end-begin))" "$log" "$evidence" > "$result.tmp"
    mv "$result.tmp" "$result"
    if [[ "$rc" == 0 ]]; then rm -rf "$tmpdir"; fi
}

while :; do
    # Reap any completed run and immediately fill its slot.
    for pid in "${!active[@]}"; do
        if [[ ! -f "${active[$pid]}" ]]; then
            kill -0 "$pid" 2>/dev/null && continue
            # The run ended without a result: report it instead of waiting forever.
            if [[ ! -f "${active[$pid]}" ]]; then
                echo "harness error: no result for ${active[$pid]}" >&2
                harness_errors=$((harness_errors + 1))
                launch_done=1
            fi
        fi
        wait "$pid" || :
        if grep -q $'\tharness:' "${active[$pid]}" 2>/dev/null; then
            harness_errors=$((harness_errors + 1))
            if ((harness_errors == 1)); then
                echo "harness error: the capture helper did not run the suite. Its output:" >&2
                cut -f6 "${active[$pid]}" | xargs -r head -c 2000 >&2 || true
            fi
            launch_done=1
        fi
        record_result "${active[$pid]}"
        unset 'active[$pid]'
    done
    if ((CAPTURE)); then crashes=$(find "$OUT/captures" -name '*.crash' -type f | wc -l | tr -d ' '); fi
    if ((crashes >= STOP_AFTER)); then launch_done=1; fi
    now=$(date +%s)
    ((now >= DEADLINE)) && launch_done=1
    if ((ITERATIONS > 0 && next_iteration > ITERATIONS)); then launch_done=1; fi
    if ((!launch_done && ${#active[@]} < JOBS)); then
        suite="${SUITE_LIST[$next_suite]}"; id="iter-${next_iteration}-${suite}"
        run_one "$next_iteration" "$suite" & active[$!]="$OUT/results/$id.tsv"
        ((next_suite+=1)); if ((next_suite >= ${#SUITE_LIST[@]})); then next_suite=0; ((next_iteration+=1)); fi
        continue
    fi
    ((${#active[@]} == 0)) && ((launch_done)) && break
    sleep 0.2
done

awk -F '\t' -v c="$crashes" 'NR>1 {n++; if ($4!="0") f++} END {printf "Summary: runs=%d failures=%d failure_rate=%.2f%% captured_crashes=%d\n", n, f, (n ? 100*f/n : 0), c}' "$RESULTS"
printf 'Evidence: %s\nResults: %s\n' "$OUT" "$RESULTS"
awk -F '\t' 'NR>1 && $4!="0" {print "  failure: "$2" rc="$4" log="$6" evidence="$7}' "$RESULTS"
((harness_errors == 0)) || exit 1
