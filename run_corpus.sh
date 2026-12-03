#!/usr/bin/env bash
# run_corpus.sh — run every ../corpus_synth_probes/cs_*.spv through the
# ddk_google_r54p3_compiler with JIT + ICD logging enabled.
#
# Usage:
#   ./run_corpus.sh [flags]
#
# Flags:
#   -i, --input DIR     Directory holding cs_*.spv   (default: corpus_synth_probes)
#   -o, --output DIR    Directory for per-file logs  (default: corpus_logs/<timestamp>)
#   -b, --binary PATH   Oracle binary                (default: build/ddk_google_r54p3_compiler)
#   -s, --stage STAGE   Shader stage                 (default: auto)
#   -t, --timeout SEC   Per-file timeout in seconds  (default: 180; 0 = no timeout)
#   -j, --jobs N        Run N files in parallel      (default: 1)
#   -k, --keep-going    Keep going after a non-zero exit (default: on)
#   -h, --help          Show this help
#
# Exit code: 0 if every file exited 0, 1 otherwise.

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

INPUT_DIR="corpus_synth_probes"
OUTPUT_DIR=""
BINARY="build/ddk_google_r54p3_compiler"
STAGE="auto"
TIMEOUT=180
JOBS=1
KEEP_GOING=1

usage() { sed -n '2,20p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
    case "$1" in
        -i|--input)   INPUT_DIR="$2"; shift 2 ;;
        -o|--output)  OUTPUT_DIR="$2"; shift 2 ;;
        -b|--binary)  BINARY="$2"; shift 2 ;;
        -s|--stage)   STAGE="$2"; shift 2 ;;
        -t|--timeout) TIMEOUT="$2"; shift 2 ;;
        -j|--jobs)    JOBS="$2"; shift 2 ;;
        -k|--keep-going) KEEP_GOING=1; shift ;;
        -h|--help)    usage; exit 0 ;;
        *) echo "Unknown argument: $1" >&2; usage; exit 2 ;;
    esac
done

if [ ! -x "$BINARY" ]; then
    echo "ERROR: oracle binary not executable: $BINARY" >&2
    exit 2
fi

shopt -s nullglob
SPVS=("$INPUT_DIR"/cs_*.spv)
shopt -u nullglob

if [ "${#SPVS[@]}" -eq 0 ]; then
    echo "ERROR: no cs_*.spv files found in $INPUT_DIR" >&2
    exit 2
fi

if [ -z "$OUTPUT_DIR" ]; then
    OUTPUT_DIR="corpus_logs/$(date +%Y%m%d_%H%M%S)"
fi
mkdir -p "$OUTPUT_DIR"

SUMMARY="$OUTPUT_DIR/summary.tsv"
printf "file\tstatus\tseconds\trva_or_note\n" > "$SUMMARY"

echo "Input : $INPUT_DIR (${#SPVS[@]} files)"
echo "Binary: $BINARY"
echo "Stage : $STAGE"
echo "Logs  : $OUTPUT_DIR"
echo "Jobs  : $JOBS   Timeout: ${TIMEOUT}s"
echo

# run_one <spv> — runs a single file, writes <log>, returns oracle exit code.
run_one() {
    local spv="$1"
    local base rc start end elapsed log
    base="$(basename "$spv" .spv)"
    log="$OUTPUT_DIR/$base.log"
    start="$(date +%s)"
    if [ "$TIMEOUT" -gt 0 ]; then
        MALI_AOT_JIT_LOG=1 MALI_AOT_ICD_LOG=1 \
            timeout "$TIMEOUT" "$BINARY" --stage "$STAGE" "$spv" >"$log" 2>&1
        rc=$?
    else
        MALI_AOT_JIT_LOG=1 MALI_AOT_ICD_LOG=1 \
            "$BINARY" --stage "$STAGE" "$spv" >"$log" 2>&1
        rc=$?
    fi
    end="$(date +%s)"
    elapsed=$((end - start))
    if [ "$rc" -eq 124 ]; then
        printf "%s\tTIMEOUT\t%s\ttimeout=%ss\n" "$base" "$elapsed" "$TIMEOUT" >> "$SUMMARY"
    elif [ "$rc" -eq 0 ]; then
        printf "%s\tPASS\t%s\t-\n" "$base" "$elapsed" >> "$SUMMARY"
    else
        printf "%s\tFAIL(%s)\t%s\t-\n" "$base" "$rc" "$elapsed" >> "$SUMMARY"
    fi
    return "$rc"
}

if [ "$JOBS" -le 1 ]; then
    pass=0; fail=0
    for spv in "${SPVS[@]}"; do
        if run_one "$spv"; then
            pass=$((pass+1))
            printf "  [PASS] %s\n" "$(basename "$spv")"
        else
            rc=$?
            fail=$((fail+1))
            printf "  [FAIL rc=%s] %s\n" "$rc" "$(basename "$spv")"
            if [ "$KEEP_GOING" -eq 0 ]; then
                echo "Stopping (keep-going disabled)."
                break
            fi
        fi
    done
else
    # Parallel mode: run JOBS at a time, then tally the summary file.
    running=0
    for spv in "${SPVS[@]}"; do
        run_one "$spv" &
        running=$((running+1))
        if [ "$running" -ge "$JOBS" ]; then
            wait -n 2>/dev/null || wait
            running=$((running-1))
        fi
    done
    wait
    pass=$(awk -F'\t' 'NR>1 && $2=="PASS"' "$SUMMARY" | wc -l)
    fail=$(awk -F'\t' 'NR>1 && $2!="PASS"' "$SUMMARY" | wc -l)
fi

echo
echo "Done. PASS=$pass FAIL=$fail  (total $((pass+fail)))"
echo "Summary: $SUMMARY"

# Non-zero exit if anything failed.
[ "$fail" -eq 0 ]
