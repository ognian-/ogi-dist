#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_builder_exact_tail_carve.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-carve-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv
header='pair\tposition\tsample\tschema\tscale\tvariant\toperations\telapsed_ns\tplanned_leaves\ttarget_leaves\tretained_leaves\treleased_leaves\tplanned_bytes\tretained_bytes\treleased_bytes\toriginal_segments\tretained_segments\treleased_segments\tplanned_elements\ttarget_elements\tretained_element_capacity\tunused_element_capacity\treleased_element_capacity\tlive_elements\toperation_constructors\toperation_copy_moves\toperation_destructors\tretained_pointer_failures\tlive_value_failures\tallocation_calls\trelease_calls\trebuilds\townership_validation_nodes\trelease_parent_nodes\tbuilder_full_token_validations\tfull_recovery\tchecksum\ttimer_boundaries'
printf '%b\n' "$header" > "$raw"

emit_row() {
  sample=$1
  scale=$2
  variant=$3
  position=BA
  if [ $((sample % 2)) -eq 1 ]; then position=AB; fi
  case "$scale" in
    small) planned=8; target=5; original_segments=1 ;;
    cache) planned=128; target=65; original_segments=1 ;;
    standard) planned=1024; target=513; original_segments=1 ;;
    *) return 1 ;;
  esac
  operations=100
  nanoseconds=100
  retained=$target
  released=$((planned - target))
  retained_segments=2
  released_segments=0
  constructors=0
  destructors=0
  pointer_failures=0
  allocations=100
  releases=100
  rebuilds=0
  ownership=10000
  release_parents=5000
  builder_validations=0
  case "$variant" in
    actual_*) nanoseconds=105; builder_validations=100 ;;
    direct_*) nanoseconds=100 ;;
    whole_*)
      nanoseconds=40
      retained=$planned
      released=0
      retained_segments=$original_segments
      released_segments=0
      release_parents=0
      ;;
    hold_*)
      nanoseconds=20
      retained=$planned
      released=0
      retained_segments=$original_segments
      released_segments=0
      ownership=0
      release_parents=0
      ;;
    rebuild_*)
      nanoseconds=300
      constructors=1700
      destructors=1700
      pointer_failures=100
      allocations=200
      releases=200
      rebuilds=100
      ownership=20000
      release_parents=10000
      builder_validations=100
      released_segments=1
      ;;
    *) return 1 ;;
  esac
  elapsed=$((nanoseconds * operations + sample))
  planned_bytes=$((planned * 4096))
  retained_bytes=$((retained * 4096))
  released_bytes=$((released * 4096))
  planned_elements=$((planned * 1024))
  target_elements=$((target * 1024 - 17))
  retained_capacity=$((retained * 1024))
  unused_capacity=$((retained_capacity - target_elements))
  released_capacity=$((released * 1024))
  case "$variant" in hold_*|whole_*) unused_capacity=0 ;; esac
  printf '%s\t%s\t%s\tcdra-builder-exact-tail-carve-v1\t%s\t%s' \
    "$sample" "$position" "$sample" "$scale" "$variant" >> "$raw"
  printf '\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s' \
    "$operations" "$elapsed" "$planned" "$target" "$retained" \
    "$released" "$planned_bytes" "$retained_bytes" "$released_bytes" \
    >> "$raw"
  printf '\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t17' \
    "$original_segments" "$retained_segments" "$released_segments" \
    "$planned_elements" "$target_elements" "$retained_capacity" \
    "$unused_capacity" "$released_capacity" >> "$raw"
  printf '\t%s\t0\t%s\t%s\t0\t%s\t%s\t%s\t%s\t%s\t%s\t1\t7\t200\n' \
    "$constructors" "$destructors" "$pointer_failures" "$allocations" \
    "$releases" "$rebuilds" "$ownership" "$release_parents" \
    "$builder_validations" >> "$raw"
}

sample=1
while [ "$sample" -le 3 ]; do
  for scale in small cache standard; do
    for topology in packed frontier; do
      for kind in actual direct whole hold rebuild; do
        emit_row "$sample" "$scale" "${kind}_${topology}"
      done
    done
  done
  sample=$((sample + 1))
done

CDRA_CARVE_TEST_SAMPLES=3 "$analyzer" "$raw" "$summary" \
  "$comparisons" "$assessment"
grep -q '^matrix[[:space:]]*pass' "$assessment"
grep -q '^correctness[[:space:]]*pass' "$assessment"
grep -q '^direct_parity[[:space:]]*pass' "$assessment"
grep -q '^reclamation[[:space:]]*pass' "$assessment"
grep -q '^timing[[:space:]]*pass' "$assessment"
grep -q '^campaign[[:space:]]*eligible' "$assessment"
test "$(awk 'END { print NR - 1 }' "$summary")" -eq 30
test "$(awk 'END { print NR - 1 }' "$comparisons")" -eq 12

bad_pointer=$temporary_dir/bad-pointer.tsv
awk -F '\t' -v OFS='\t' '
  $6 == "actual_packed" && $5 == "cache" { $28 = 1 }
  { print }
' "$raw" > "$bad_pointer"
if CDRA_CARVE_TEST_SAMPLES=3 "$analyzer" "$bad_pointer" \
    "$temporary_dir/a" "$temporary_dir/b" "$temporary_dir/c" 2>/dev/null; then
  echo "exact-tail-carve analyzer accepted a retained-pointer failure" >&2
  exit 1
fi

bad_bytes=$temporary_dir/bad-bytes.tsv
awk -F '\t' -v OFS='\t' '
  $6 == "direct_frontier" && $5 == "standard" { ++$15 }
  { print }
' "$raw" > "$bad_bytes"
if CDRA_CARVE_TEST_SAMPLES=3 "$analyzer" "$bad_bytes" \
    "$temporary_dir/d" "$temporary_dir/e" "$temporary_dir/f" 2>/dev/null; then
  echo "exact-tail-carve analyzer accepted inexact reclamation" >&2
  exit 1
fi

slow_actual=$temporary_dir/slow-actual.tsv
awk -F '\t' -v OFS='\t' '
  $6 == "actual_packed" && $5 == "cache" { $8 = $7 * 400 }
  { print }
' "$raw" > "$slow_actual"
CDRA_CARVE_TEST_SAMPLES=3 "$analyzer" "$slow_actual" \
  "$temporary_dir/slow-summary" "$temporary_dir/slow-comparisons" \
  "$temporary_dir/slow-assessment"
grep -q '^timing[[:space:]]*below_gate' "$temporary_dir/slow-assessment"
grep -q '^campaign[[:space:]]*stop' "$temporary_dir/slow-assessment"

bad_header=$temporary_dir/bad-header.tsv
sed '1s/timer_boundaries/wrong/' "$raw" > "$bad_header"
if "$analyzer" "$bad_header" "$temporary_dir/g" "$temporary_dir/h" \
    "$temporary_dir/i" 2>/dev/null; then
  echo "exact-tail-carve analyzer accepted a bad schema" >&2
  exit 1
fi

if "$analyzer" "$raw" "$raw" "$temporary_dir/j" "$temporary_dir/k" \
    2>/dev/null; then
  echo "exact-tail-carve analyzer accepted raw/output aliasing" >&2
  exit 1
fi

puts='PASS: CDRA builder exact-tail-carve analyzer fail-closed mutations'
printf '%s\n' "$puts"
