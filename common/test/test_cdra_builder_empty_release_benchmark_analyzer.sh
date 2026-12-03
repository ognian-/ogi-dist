#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_builder_empty_release.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-builder-empty-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv

printf '%b\n' \
  'pair\tposition\tsample\tschema\tworkload\tscale\tvariant\tvalue_kind\toperations\telapsed_ns\trequested_bytes\tallocated_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_entries\tdirectory_capacity\tdirectory_bytes\tsegments\tplanned_elements\tconstructed_elements\tdestroyed_elements\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tallocator_plan_attempts\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tbuilder_full_token_validations\tcomplete_validation_passes\tvalidation_publications\tstate_resets\tlargest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\ttimer_boundaries' \
  > "$raw"

empty_variants='direct_duplicate_packed direct_single_packed direct_duplicate_frontier direct_single_frontier actual_baseline_packed actual_candidate_packed actual_baseline_frontier actual_candidate_frontier raw_packed raw_frontier page'

emit_row() {
  sample=$1
  workload=$2
  scale=$3
  variant=$4
  position=BA
  if [ $((sample % 2)) -eq 1 ]; then position=AB; fi
  operations=100
  elapsed=100000
  kind=none
  frontier=0
  constructed=0
  destroyed=0
  destructors=0
  ownership=1000
  builder_validations=0
  passes=100
  publications=0
  resets=0

  case "$variant" in
    *_frontier|raw_frontier) frontier=168 ;;
  esac
  case "$variant" in
    direct_duplicate_*) ownership=2000; builder_validations=100; passes=200; publications=100; resets=100 ;;
    direct_single_*) elapsed=94000; builder_validations=100; passes=100; publications=100; resets=100 ;;
    actual_baseline_*) kind=trivial; ownership=2000; builder_validations=100; passes=200; publications=100; resets=100 ;;
    actual_candidate_*) kind=trivial; elapsed=94000; builder_validations=100; passes=100; publications=100; resets=100 ;;
    raw_*) elapsed=95000 ;;
    page) elapsed=105000; ownership=0; passes=0 ;;
    live_baseline|live_candidate)
      kind=nontrivial
      ownership=3000
      builder_validations=200
      passes=300
      publications=200
      resets=100
      constructed=1000
      destroyed=1000
      destructors=1000
      ;;
  esac
  elapsed=$((elapsed + sample * 10))
  printf '%b\n' \
    "$sample\t$position\t$sample\tcdra-builder-empty-release-v1\t$workload\t$scale\t$variant\t$kind\t$operations\t$elapsed\t100000\t102400\t0\t4096\t524288\t$frontier\t440\t2\t8\t128\t200\t1000000\t$constructed\t$destroyed\t0\t$destructors\t0\t100\t100\t100\t$ownership\t100\t100\t100\t$builder_validations\t$passes\t$publications\t$resets\t4294967296\t1\t1\t17\t200" \
    >> "$raw"
}

sample=1
while [ "$sample" -le 3 ]; do
  for scale in small cache standard; do
    for variant in $empty_variants; do
      emit_row "$sample" release_empty "$scale" "$variant"
    done
  done
  for scale in cache standard; do
    for workload in release_full lifecycle; do
      emit_row "$sample" "$workload" "$scale" live_baseline
      emit_row "$sample" "$workload" "$scale" live_candidate
    done
  done
  sample=$((sample + 1))
done

CDRA_EMPTY_TEST_SAMPLES=3 "$analyzer" "$raw" "$summary" \
  "$comparisons" "$assessment"
grep -q '^matrix[[:space:]]*pass' "$assessment"
grep -q '^correctness[[:space:]]*pass' "$assessment"
grep -q '^validation_work[[:space:]]*pass' "$assessment"
grep -q '^empty_release_candidate[[:space:]]*eligible' "$assessment"
test "$(awk 'END { print NR - 1 }' "$summary")" -eq 41

# The explicit-API campaign additionally requires a material absolute saving
# from the actual builder, not only from the direct kernel. Preserve the older
# analyzer mode for its historical campaign, and prove the opt-in gate rejects
# a ratio win that saves less than 35 ns per call.
weak_actual=$temporary_dir/weak-actual.tsv
awk -F '\t' -v OFS='\t' '
  $7 ~ /^actual_candidate_/ { $10 = 96900 + ($1 * 10) }
  { print }
' "$raw" > "$weak_actual"
CDRA_EMPTY_TEST_SAMPLES=3 "$analyzer" "$weak_actual" \
  "$temporary_dir/weak-summary" "$temporary_dir/weak-comparisons" \
  "$temporary_dir/weak-assessment"
grep -q '^actual_empty_release[[:space:]]*eligible' \
  "$temporary_dir/weak-assessment"
CDRA_EMPTY_TEST_SAMPLES=3 CDRA_EMPTY_REQUIRE_ACTUAL_SAVINGS=1 \
  "$analyzer" "$weak_actual" "$temporary_dir/strict-summary" \
  "$temporary_dir/strict-comparisons" "$temporary_dir/strict-assessment"
grep -q '^actual_empty_release[[:space:]]*below_gate' \
  "$temporary_dir/strict-assessment"
grep -q '^empty_release_candidate[[:space:]]*stop' \
  "$temporary_dir/strict-assessment"

if "$analyzer" "$raw" "$temporary_dir/a" "$temporary_dir/b" \
    "$temporary_dir/c" 2>/dev/null; then
  echo "analyzer accepted three production samples" >&2
  exit 1
fi

bad_header=$temporary_dir/bad-header.tsv
sed '1s/timer_boundaries/timer_reads/' "$raw" > "$bad_header"
if CDRA_EMPTY_TEST_SAMPLES=3 "$analyzer" "$bad_header" \
    "$temporary_dir/d" "$temporary_dir/e" "$temporary_dir/f" 2>/dev/null; then
  echo "analyzer accepted a bad header" >&2
  exit 1
fi

duplicate=$temporary_dir/duplicate.tsv
cp "$raw" "$duplicate"
sed -n '2p' "$raw" >> "$duplicate"
if CDRA_EMPTY_TEST_SAMPLES=3 "$analyzer" "$duplicate" \
    "$temporary_dir/g" "$temporary_dir/h" "$temporary_dir/i" 2>/dev/null; then
  echo "analyzer accepted a duplicate sample" >&2
  exit 1
fi

missing=$temporary_dir/missing.tsv
awk -F '\t' 'NR == 1 || $7 != "page"' "$raw" > "$missing"
if CDRA_EMPTY_TEST_SAMPLES=3 "$analyzer" "$missing" \
    "$temporary_dir/j" "$temporary_dir/k" "$temporary_dir/l" 2>/dev/null; then
  echo "analyzer accepted a missing group" >&2
  exit 1
fi

bad_position=$temporary_dir/bad-position.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 { $2 = "BA" } { print }' "$raw" > "$bad_position"
if CDRA_EMPTY_TEST_SAMPLES=3 "$analyzer" "$bad_position" \
    "$temporary_dir/m" "$temporary_dir/n" "$temporary_dir/o" 2>/dev/null; then
  echo "analyzer accepted broken AB/BA order" >&2
  exit 1
fi

bad_counter=$temporary_dir/bad-counter.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 { $35 = 99 } { print }' "$raw" > "$bad_counter"
if CDRA_EMPTY_TEST_SAMPLES=3 "$analyzer" "$bad_counter" \
    "$temporary_dir/p" "$temporary_dir/q" "$temporary_dir/r" 2>/dev/null; then
  echo "analyzer accepted counter drift" >&2
  exit 1
fi

bad_ownership=$temporary_dir/bad-ownership.tsv
awk -F '\t' -v OFS='\t' \
  '$7 == "direct_single_packed" { $31 = 999 } { print }' "$raw" \
  > "$bad_ownership"
if CDRA_EMPTY_TEST_SAMPLES=3 "$analyzer" "$bad_ownership" \
    "$temporary_dir/s" "$temporary_dir/t" "$temporary_dir/u" 2>/dev/null; then
  echo "analyzer accepted incorrect validation work" >&2
  exit 1
fi

bad_recovery=$temporary_dir/bad-recovery.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 { $41 = 0 } { print }' "$raw" > "$bad_recovery"
if CDRA_EMPTY_TEST_SAMPLES=3 "$analyzer" "$bad_recovery" \
    "$temporary_dir/v" "$temporary_dir/w" "$temporary_dir/x" 2>/dev/null; then
  echo "analyzer accepted incomplete recovery" >&2
  exit 1
fi

echo "PASS: CDRA empty-release analyzer rejects malformed evidence"
