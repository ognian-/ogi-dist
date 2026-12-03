#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_builder_detachable_tail.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-tail-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv
header='pair\tposition\tsample\tschema\tscale\tvariant\toperations\telapsed_ns\tprefix_leaves\ttail_leaves\ttotal_leaves\tretained_leaves\tdecision_released_leaves\tretained_bytes\tdecision_released_bytes\tprefix_segments\tfinal_segments\tprefix_planned_elements\ttail_planned_elements\tfinal_planned_elements\tfinal_element_capacity\tlive_elements\toperation_constructors\toperation_copy_moves\toperation_destructors\tretained_pointer_failures\tlive_value_failures\tallocation_calls\trelease_calls\townership_validation_nodes\trelease_parent_nodes\tacquire_searches\tsplit_operations\tcoalesce_operations\tbuilder_full_token_validations\tfull_recovery\tchecksum\ttimer_boundaries'
printf '%b\n' "$header" > "$raw"

emit_row() {
  sample=$1
  scale=$2
  variant=$3
  position=BA
  if [ $((sample % 2)) -eq 1 ]; then position=AB; fi
  case "$scale" in
    cache) prefix=65; tail=64 ;;
    standard) prefix=513; tail=512 ;;
    *) return 1 ;;
  esac
  operations=100
  epl=1024
  total=$((prefix + tail))
  prefix_plan=$((prefix * epl - 17))
  tail_plan=$((tail * epl))
  final_plan=$((prefix_plan + tail_plan))
  final_capacity=$((total * epl))
  retained=$total
  released=0
  nanoseconds=450
  constructors=1700
  destructors=1700
  allocations=100
  releases=100
  ownership=1000
  release_parents=500
  validations=100
  prefix_segments=2
  final_segments=2
  case "$variant" in
    surrender_*)
      nanoseconds=100; retained=$prefix; released=$tail
      constructors=0; destructors=0; allocations=200; releases=200
      validations=100; final_plan=$prefix_plan; final_capacity=$((prefix * epl))
      ;;
    direct_*)
      nanoseconds=100; retained=$prefix; released=$tail
      constructors=0; destructors=0; allocations=200; releases=200
      validations=0; final_plan=$prefix_plan; final_capacity=$((prefix * epl))
      ;;
    lifecycle_surrender_*)
      nanoseconds=500; retained=$prefix; released=$tail
      allocations=200; releases=200; validations=200
      final_plan=$prefix_plan; final_capacity=$((prefix * epl))
      ;;
    rebuild_*)
      nanoseconds=700; retained=$prefix; released=$tail
      constructors=3400; destructors=3400; allocations=200; releases=200
      validations=200; final_plan=$prefix_plan; final_capacity=$((prefix * epl))
      ;;
    hold_*) ;;
    whole_*)
      nanoseconds=80; constructors=0; destructors=0
      ownership=1000; release_parents=0; validations=0
      ;;
    activate_*)
      nanoseconds=120; constructors=0; destructors=0
      allocations=200; releases=200; ownership=2000; release_parents=0
      validations=100; final_segments=3
      ;;
    lifecycle_activate_*)
      nanoseconds=1000; constructors=$((final_plan * operations))
      destructors=$constructors; allocations=200; releases=200
      validations=200; final_segments=0
      ;;
    ordinary_full_*)
      nanoseconds=900; constructors=$((final_plan * operations))
      destructors=$constructors
      ;;
    *) return 1 ;;
  esac
  elapsed=$((nanoseconds * operations + sample))
  retained_bytes=$((retained * 4096))
  released_bytes=$((released * 4096))
  printf '%s\t%s\t%s\tcdra-builder-detachable-tail-v1\t%s\t%s' \
    "$sample" "$position" "$sample" "$scale" "$variant" >> "$raw"
  printf '\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s' \
    "$operations" "$elapsed" "$prefix" "$tail" "$total" "$retained" \
    "$released" "$retained_bytes" "$released_bytes" >> "$raw"
  printf '\t%s\t%s\t%s\t%s\t%s\t%s\t17' \
    "$prefix_segments" "$final_segments" "$prefix_plan" "$tail_plan" \
    "$final_plan" "$final_capacity" >> "$raw"
  printf '\t%s\t0\t%s\t0\t0\t%s\t%s\t%s\t%s\t200\t300\t200\t%s\t1\t7\t%s\n' \
    "$constructors" "$destructors" "$allocations" "$releases" \
    "$ownership" "$release_parents" "$validations" "$((operations * 2))" \
    >> "$raw"
}

sample=1
while [ "$sample" -le 3 ]; do
  for scale in cache standard; do
    for topology in packed frontier; do
      for kind in surrender direct lifecycle_surrender rebuild hold whole \
                  activate lifecycle_activate ordinary_full; do
        emit_row "$sample" "$scale" "${kind}_${topology}"
      done
    done
  done
  sample=$((sample + 1))
done

CDRA_DETACHABLE_TEST_SAMPLES=3 "$analyzer" "$raw" "$summary" \
  "$comparisons" "$assessment"
grep -q '^matrix[[:space:]]*pass' "$assessment"
grep -q '^correctness[[:space:]]*pass' "$assessment"
grep -q '^direct_parity[[:space:]]*pass' "$assessment"
grep -q '^reclamation[[:space:]]*pass' "$assessment"
grep -q '^timing[[:space:]]*pass' "$assessment"
grep -q '^campaign[[:space:]]*eligible' "$assessment"
test "$(awk 'END { print NR - 1 }' "$summary")" -eq 36
test "$(awk 'END { print NR - 1 }' "$comparisons")" -eq 20

bad_pointer=$temporary_dir/bad-pointer.tsv
awk -F '\t' -v OFS='\t' '
  $6 == "surrender_packed" && $5 == "cache" { $26 = 1 }
  { print }
' "$raw" > "$bad_pointer"
if CDRA_DETACHABLE_TEST_SAMPLES=3 "$analyzer" "$bad_pointer" \
    "$temporary_dir/a" "$temporary_dir/b" "$temporary_dir/c" 2>/dev/null; then
  echo "detachable-tail analyzer accepted a retained-pointer failure" >&2
  exit 1
fi

bad_bytes=$temporary_dir/bad-bytes.tsv
awk -F '\t' -v OFS='\t' '
  $6 == "direct_frontier" && $5 == "standard" { ++$15 }
  { print }
' "$raw" > "$bad_bytes"
if CDRA_DETACHABLE_TEST_SAMPLES=3 "$analyzer" "$bad_bytes" \
    "$temporary_dir/d" "$temporary_dir/e" "$temporary_dir/f" 2>/dev/null; then
  echo "detachable-tail analyzer accepted inexact reclamation" >&2
  exit 1
fi

bad_parity=$temporary_dir/bad-parity.tsv
awk -F '\t' -v OFS='\t' '
  $6 == "surrender_frontier" && $5 == "cache" { ++$30 }
  { print }
' "$raw" > "$bad_parity"
if CDRA_DETACHABLE_TEST_SAMPLES=3 "$analyzer" "$bad_parity" \
    "$temporary_dir/g" "$temporary_dir/h" "$temporary_dir/i" 2>/dev/null; then
  echo "detachable-tail analyzer accepted allocator-work divergence" >&2
  exit 1
fi

slow=$temporary_dir/slow.tsv
awk -F '\t' -v OFS='\t' '
  $6 == "surrender_packed" && $5 == "cache" { $8 = $7 * 1000 }
  { print }
' "$raw" > "$slow"
CDRA_DETACHABLE_TEST_SAMPLES=3 "$analyzer" "$slow" \
  "$temporary_dir/slow-summary" "$temporary_dir/slow-comparisons" \
  "$temporary_dir/slow-assessment"
grep -q '^timing[[:space:]]*below_gate' "$temporary_dir/slow-assessment"
grep -q '^campaign[[:space:]]*stop' "$temporary_dir/slow-assessment"

bad_header=$temporary_dir/bad-header.tsv
sed '1s/timer_boundaries/wrong/' "$raw" > "$bad_header"
if "$analyzer" "$bad_header" "$temporary_dir/j" "$temporary_dir/k" \
    "$temporary_dir/l" 2>/dev/null; then
  echo "detachable-tail analyzer accepted a bad schema" >&2
  exit 1
fi

if "$analyzer" "$raw" "$raw" "$temporary_dir/m" "$temporary_dir/n" \
    2>/dev/null; then
  echo "detachable-tail analyzer accepted raw/output aliasing" >&2
  exit 1
fi

printf '%s\n' 'PASS: CDRA detachable-tail analyzer fail-closed mutations'
