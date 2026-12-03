#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_builder_fast_path.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-builder-fast-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv

printf '%b\n' \
  'pair\tposition\tsample\tschema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_provisioned_bytes\tsegments_returned\telements_constructed\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tallocator_plan_attempts\tenvelope_visited_nodes\tfallback_visited_nodes\tclaim_preflight_nodes\tclaim_commit_nodes\trelease_parent_nodes\townership_validation_nodes\tsplit_operations\tcoalesce_operations\tlargest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\tbuilder_plan_attempts\tbuilder_plan_successes\tconstruction_chunk_queries\tconstruction_commits\tbuilder_full_token_validations\tbuilder_cursor_creations\tbuilder_cursor_transitions\tbuilder_segment_inspections\tcoordinate_materializations\tfirst_touch_bytes\ttimer_boundaries' \
  > "$raw"

variants='builder_packed legacy_packed builder_frontier legacy_frontier raw_packed raw_frontier page'
workloads='layout segment_query acquire fragmented_acquire coordinate_materialize ownership_validate construct_cold construct_warm construction_state seal cursor_create cursor_traverse reverse_destroy release_empty release_constructed first_touch lifecycle cursor_lifecycle'

applicable() {
  case "$1:$2" in
    layout:builder_packed) return 0 ;;
    layout:*|segment_query:legacy_*|segment_query:raw_*|segment_query:page) return 1 ;;
    segment_query:builder_packed|segment_query:builder_frontier) return 0 ;;
    acquire:*|fragmented_acquire:*|release_empty:*|lifecycle:*|cursor_lifecycle:*) return 0 ;;
    reverse_destroy:raw_packed|reverse_destroy:raw_frontier|reverse_destroy:page) return 0 ;;
    reverse_destroy:*) return 1 ;;
    construction_state:builder_packed|construction_state:builder_frontier) return 0 ;;
    construction_state:*) return 1 ;;
    seal:builder_packed|seal:builder_frontier) return 0 ;;
    seal:*) return 1 ;;
    coordinate_materialize:legacy_*|ownership_validate:legacy_*|construct_cold:legacy_*|construct_warm:legacy_*|seal:legacy_*|cursor_create:legacy_*|cursor_traverse:legacy_*|release_constructed:legacy_*|first_touch:legacy_*) return 1 ;;
    coordinate_materialize:*|ownership_validate:*|construct_cold:*|construct_warm:*|seal:*|cursor_create:*|cursor_traverse:*|release_constructed:*|first_touch:*) return 0 ;;
    *) return 1 ;;
  esac
}

emit_row() {
  sample=$1
  workload=$2
  variant=$3
  operations=100
  elapsed=$((1000 + sample * 2))
  metadata=524288
  frontier=0
  bookkeeping=440
  allocations=0
  releases=0
  plans=0
  builder_plans=0
  builder_successes=0
  validations=0
  cursor_creations=0
  coordinates=0
  touch=0

  case "$variant" in
    builder_frontier|legacy_frontier|raw_frontier) frontier=168 ;;
    page) metadata=147716; bookkeeping=320 ;;
  esac
  case "$workload" in
    layout) ;;
    segment_query)
      plans=100
      ;;
    *)
      allocations=1
      releases=1
      case "$variant" in
        page) plans=0 ;;
        legacy_packed|legacy_frontier) plans=2 ;;
        *) plans=1 ;;
      esac
      case "$variant" in
        builder_*|legacy_*) builder_plans=1; builder_successes=1 ;;
      esac
      ;;
  esac
  if [ "$workload" = fragmented_acquire ]; then
    case "$variant" in
      page) plans=0 ;;
      legacy_packed|legacy_frontier) plans=3 ;;
      *) plans=2 ;;
    esac
  fi
  case "$workload" in
    ownership_validate) validations=100 ;;
    coordinate_materialize) coordinates=100 ;;
    cursor_create|cursor_traverse|cursor_lifecycle) cursor_creations=1 ;;
    first_touch) touch=4096 ;;
  esac

  position=BA
  if [ $((sample % 2)) -eq 1 ]; then position=AB; fi
  printf '%b\n' \
    "$sample\t$position\t$sample\tcdra-builder-fast-v1\t$workload\t$variant\t$operations\t$elapsed\t0\t0\t0\t0\t0\t0\t$metadata\t$frontier\t$bookkeeping\t0\t8\t128\t0\t0\t0\t0\t0\t$allocations\t$releases\t$plans\t0\t0\t0\t0\t0\t$validations\t0\t0\t4294967296\t1\t1\t7\t$builder_plans\t$builder_successes\t0\t0\t0\t$cursor_creations\t0\t0\t$coordinates\t$touch\t2" \
    >> "$raw"
}

sample=1
while [ "$sample" -le 3 ]; do
  for workload in $workloads; do
    for variant in $variants; do
      if applicable "$workload" "$variant"; then
        emit_row "$sample" "$workload" "$variant"
      fi
    done
  done
  sample=$((sample + 1))
done

CDRA_FAST_TEST_SAMPLES=3 \
  "$analyzer" "$raw" "$summary" "$comparisons" "$assessment"
grep -q '^matrix[[:space:]]*pass' "$assessment"
grep -q '^correctness[[:space:]]*pass' "$assessment"
grep -q '^single_plan[[:space:]]*pass' "$assessment"
grep -q '^lease_evidence[[:space:]]*stop' "$assessment"
test "$(awk 'END { print NR - 1 }' "$summary")" -eq 85

if "$analyzer" "$raw" "$temporary_dir/short-summary" \
    "$temporary_dir/short-comparisons" "$temporary_dir/short-assessment" \
    2>/dev/null; then
  echo "analyzer accepted a production matrix with only three samples" >&2
  exit 1
fi

bad_header=$temporary_dir/bad-header.tsv
sed '1s/timer_boundaries/timer_reads/' "$raw" > "$bad_header"
if CDRA_FAST_TEST_SAMPLES=3 \
    "$analyzer" "$bad_header" "$temporary_dir/a" "$temporary_dir/b" \
    "$temporary_dir/c" 2>/dev/null; then
  echo "analyzer accepted a bad header" >&2
  exit 1
fi

bad_invariant=$temporary_dir/bad-invariant.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 { $11 = 1 } { print }' "$raw" \
  > "$bad_invariant"
if CDRA_FAST_TEST_SAMPLES=3 \
    "$analyzer" "$bad_invariant" "$temporary_dir/d" "$temporary_dir/e" \
    "$temporary_dir/f" 2>/dev/null; then
  echo "analyzer accepted invariant drift" >&2
  exit 1
fi

duplicate=$temporary_dir/duplicate.tsv
cp "$raw" "$duplicate"
sed -n '2p' "$raw" >> "$duplicate"
if CDRA_FAST_TEST_SAMPLES=3 \
    "$analyzer" "$duplicate" "$temporary_dir/g" "$temporary_dir/h" \
    "$temporary_dir/i" 2>/dev/null; then
  echo "analyzer accepted a duplicate sample" >&2
  exit 1
fi

bad_position=$temporary_dir/bad-position.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 { $2 = "BA" } { print }' "$raw" \
  > "$bad_position"
if CDRA_FAST_TEST_SAMPLES=3 \
    "$analyzer" "$bad_position" "$temporary_dir/m" "$temporary_dir/n" \
    "$temporary_dir/o" 2>/dev/null; then
  echo "analyzer accepted a broken AB/BA position" >&2
  exit 1
fi

missing=$temporary_dir/missing.tsv
awk -F '\t' '$5 != "layout"' "$raw" > "$missing"
if CDRA_FAST_TEST_SAMPLES=3 \
    "$analyzer" "$missing" "$temporary_dir/j" "$temporary_dir/k" \
    "$temporary_dir/l" 2>/dev/null; then
  echo "analyzer accepted a missing group" >&2
  exit 1
fi

echo "PASS: CDRA builder fast-path analyzer rejects malformed evidence"
