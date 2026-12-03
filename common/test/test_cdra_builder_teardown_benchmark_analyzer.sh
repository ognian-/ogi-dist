#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_builder_teardown.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-builder-teardown-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv

header='pair\tposition\tsample\tschema\tworkload\tscale\tvariant\tvalue_kind\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_bytes\tsegments_returned\tplanned_elements\telements_constructed\tlogical_destroyed_elements\taccounted_elements\tbuilder_constructed_elements\tbuilder_destroyed_elements\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tallocator_plan_attempts\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tbuilder_full_token_validations\tdestruction_segment_visits\tdestruction_element_visits\taccounting_publications\tstate_resets\tcorrupt_rejections\tlargest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\ttimer_boundaries'
printf '%b\n' "$header" > "$raw"

emit_row() {
  workload=$1
  scale=$2
  variant=$3
  value_kind=$4
  sample=$5
  if [ $((sample % 2)) -eq 1 ]; then position=AB; else position=BA; fi

  operations=100
  elapsed=$((900 + sample * 10))
  planned=100
  constructed=0
  logical=0
  accounted=0
  builder_constructed=0
  builder_destroyed=0
  destructors=0
  allocations=1
  releases=1
  validations=0
  segment_visits=0
  element_visits=0
  publications=0
  resets=0

  case "$workload" in
    destroy_trivial|destroy_nontrivial)
      constructed=100
      logical=100
      accounted=100
      if [ "$variant" = legacy_kernel ]; then
        element_visits=100
        publications=100
      elif [ "$workload" = destroy_nontrivial ]; then
        element_visits=100
        publications=1
      else
        publications=1
      fi
      if [ "$element_visits" -ne 0 ]; then segment_visits=2; fi
      allocations=0
      releases=0
      ;;
    account_trivial|account_nontrivial)
      accounted=100
      if [ "$variant" = legacy_kernel ]; then publications=100; else publications=1; fi
      allocations=0
      releases=0
      ;;
    validate)
      validations=101
      resets=1
      ;;
    allocator_release)
      ;;
    release_empty)
      resets=1
      ;;
    release_partial|release_full|lifecycle)
      constructed=100
      logical=100
      accounted=100
      element_visits=100
      if [ "$variant" = builder_trivial_packed ]; then
        element_visits=0
        publications=1
        resets=1
        builder_constructed=100
        builder_destroyed=100
      elif [ "$variant" = builder_nontrivial_packed ]; then
        publications=100
        resets=1
        builder_constructed=100
        builder_destroyed=100
      fi
      ;;
    builder_reset)
      planned=0
      resets=100
      allocations=100
      releases=100
      ;;
  esac

  case "$variant" in
    builder_packed|builder_frontier|builder_trivial_packed|builder_trivial_frontier|builder_nontrivial_packed)
      builder_constructed=$constructed
      builder_destroyed=$logical
      ;;
  esac
  if [ "$value_kind" = nontrivial ] &&
     [ "$workload" != account_nontrivial ]; then
    destructors=$constructed
  fi

  printf '%s\t%s\t%s\tcdra-builder-teardown-v1\t%s\t%s\t%s\t%s' \
    "$sample" "$position" "$sample" "$workload" "$scale" "$variant" \
    "$value_kind" >> "$raw"
  printf '\t%s\t%s\t0\t0\t0\t0\t0\t0\t1\t0\t1\t1\t8\t128\t1' \
    "$operations" "$elapsed" >> "$raw"
  printf '\t%s\t%s\t%s\t%s\t%s\t%s\t0\t%s\t0\t%s\t%s\t1\t1\t1\t1\t1\t%s' \
    "$planned" "$constructed" "$logical" "$accounted" \
    "$builder_constructed" "$builder_destroyed" "$destructors" \
    "$allocations" "$releases" "$validations" >> "$raw"
  printf '\t%s\t%s\t%s\t%s\t%s\t4294967296\t1\t1\t7\t2\n' \
    "$segment_visits" "$element_visits" "$publications" "$resets" \
    "0" >> "$raw"
}

for sample in 1 2 3; do
  for scale in small cache standard; do
    for workload in destroy_trivial account_trivial; do
      emit_row "$workload" "$scale" legacy_kernel trivial "$sample"
      emit_row "$workload" "$scale" candidate_kernel trivial "$sample"
    done
    for workload in destroy_nontrivial account_nontrivial; do
      emit_row "$workload" "$scale" legacy_kernel nontrivial "$sample"
      emit_row "$workload" "$scale" candidate_kernel nontrivial "$sample"
    done
    emit_row validate "$scale" builder_packed none "$sample"
    emit_row validate "$scale" builder_frontier none "$sample"
    emit_row allocator_release "$scale" raw_packed none "$sample"
    emit_row allocator_release "$scale" raw_frontier none "$sample"
    emit_row allocator_release "$scale" page none "$sample"
    for workload in release_partial release_full lifecycle; do
      emit_row "$workload" "$scale" builder_trivial_packed trivial "$sample"
      emit_row "$workload" "$scale" builder_nontrivial_packed nontrivial "$sample"
      emit_row "$workload" "$scale" raw_packed nontrivial "$sample"
      emit_row "$workload" "$scale" page nontrivial "$sample"
    done
  done
  emit_row release_empty standard builder_trivial_packed trivial "$sample"
  emit_row release_empty standard builder_trivial_frontier trivial "$sample"
  emit_row release_empty standard raw_packed none "$sample"
  emit_row release_empty standard raw_frontier none "$sample"
  emit_row release_empty standard page none "$sample"
  emit_row builder_reset none builder_trivial_packed trivial "$sample"
done

CDRA_TEARDOWN_TEST_SAMPLES=3 "$analyzer" "$raw" "$summary" \
  "$comparisons" "$assessment"
awk -F '\t' '
  $1 == "matrix" && $2 == "pass" { matrix = 1 }
  $1 == "correctness" && $2 == "pass" { correctness = 1 }
  $1 == "trivial_constant_work" && $2 == "pass" { trivial = 1 }
  $1 == "nontrivial_publication" && $2 == "preserved" { publication = 1 }
  $1 == "nontrivial_candidate" && $2 == "stop" { stopped = 1 }
  END { exit !(matrix && correctness && trivial && publication && stopped) }
' "$assessment"

duplicate=$temporary_dir/duplicate.tsv
cp "$raw" "$duplicate"
sed -n '2p' "$raw" >> "$duplicate"
if CDRA_TEARDOWN_TEST_SAMPLES=3 "$analyzer" "$duplicate" \
    "$temporary_dir/duplicate-summary.tsv" \
    "$temporary_dir/duplicate-comparisons.tsv" \
    "$temporary_dir/duplicate-assessment.tsv" >/dev/null 2>&1; then
  echo "duplicate sample was accepted" >&2
  exit 1
fi

missing=$temporary_dir/missing.tsv
sed '$d' "$raw" > "$missing"
if CDRA_TEARDOWN_TEST_SAMPLES=3 "$analyzer" "$missing" \
    "$temporary_dir/missing-summary.tsv" \
    "$temporary_dir/missing-comparisons.tsv" \
    "$temporary_dir/missing-assessment.tsv" >/dev/null 2>&1; then
  echo "nonuniform sample matrix was accepted" >&2
  exit 1
fi

bad_work=$temporary_dir/bad-work.tsv
awk -F '\t' -v OFS='\t' '
  $5 == "destroy_trivial" && $7 == "candidate_kernel" && !changed {
    $42 = 1
    changed = 1
  }
  { print }
' "$raw" > "$bad_work"
if CDRA_TEARDOWN_TEST_SAMPLES=3 "$analyzer" "$bad_work" \
    "$temporary_dir/bad-work-summary.tsv" \
    "$temporary_dir/bad-work-comparisons.tsv" \
    "$temporary_dir/bad-work-assessment.tsv" >/dev/null 2>&1; then
  echo "trivial element walk was accepted" >&2
  exit 1
fi

bad_header=$temporary_dir/bad-header.tsv
sed '1s/timer_boundaries/timers/' "$raw" > "$bad_header"
if CDRA_TEARDOWN_TEST_SAMPLES=3 "$analyzer" "$bad_header" \
    "$temporary_dir/bad-header-summary.tsv" \
    "$temporary_dir/bad-header-comparisons.tsv" \
    "$temporary_dir/bad-header-assessment.tsv" >/dev/null 2>&1; then
  echo "malformed header was accepted" >&2
  exit 1
fi

echo "PASS: CDRA builder teardown analyzer fail-closed matrix"
