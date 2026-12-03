#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_heterogeneous_phase.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-heterogeneous-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
header='comparison\tpair\tposition\tside\tschema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\tgroup_count\tobject_count\tobject_bytes\tpayload_bytes\talignment_padding_bytes\trequired_alignment\treserved_leaves\tinner_cycles\tallocation_calls\trelease_calls\trecycle_calls\tpeak_reserved_bytes\tpeak_live_bytes\treserved_per_live_milli\tacquire_searches\tvisited_nodes\texact_claim_attempts\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tallocator_bytes\tregion_bytes\ttyped_state_bytes\tview_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\tstable_address_failures\tlive_value_failures\tglobal_mutation_failures\tfull_recovery\tchecksum\ttimer_boundaries'
printf '%b\n' "$header" > "$raw"

emit() {
  comparison=$1 recipe=$2 occupancy=$3 reuse=$4 topology=$5 side=$6
  case "$comparison:$side" in
    phase_reenter:A|phase_bump:A) variant=typed_phase_$topology ;;
    phase_reenter:B|reenter_bump:A) variant=typed_reenter_$topology ;;
    phase_bump:B) variant=bump_phase_$topology ;;
    reenter_bump:B|isolation_bump_reenter:A|isolation_bump_reenter:B)
      variant=bump_reenter_$topology ;;
    *) return 1 ;;
  esac
  operations=100
  inner=$((operations * reuse))
  case "$variant" in
    *_phase_*) allocations=$operations; recycles=$inner ;;
    *) allocations=$inner; recycles=0 ;;
  esac
  case "$recipe:$occupancy" in
    dense:half) groups=3; objects=26; object_bytes=2048; payload=2048; padding=0; alignment=8; ratio=2000 ;;
    dense:high) groups=3; objects=45; object_bytes=3200; payload=3200; padding=0; alignment=8; ratio=1280 ;;
    padded:half) groups=16; objects=16; object_bytes=1088; payload=2048; padding=960; alignment=128; ratio=3764 ;;
    padded:high) groups=17; objects=34; object_bytes=2240; payload=3200; padding=960; alignment=128; ratio=1828 ;;
  esac
  case "$comparison:$reuse:$side" in
    phase_reenter:1:*) per_phase=100 ;;
    phase_reenter:4:A) per_phase=600 ;;
    phase_reenter:4:B) per_phase=800 ;;
    phase_reenter:16:A) per_phase=2000 ;;
    phase_reenter:16:B) per_phase=4000 ;;
    phase_bump:16:A) per_phase=2000 ;;
    phase_bump:16:B) per_phase=2100 ;;
    isolation_bump_reenter:4:*) per_phase=100 ;;
    *) per_phase=1000 ;;
  esac
  elapsed=$((operations * per_phase))
  case "$variant" in
    typed_*) phase_bytes=96; view_bytes=16; bump_bytes=0 ;;
    *) phase_bytes=0; view_bytes=0; bump_bytes=24 ;;
  esac
  lifetimes=$((inner * objects))
  pair=1
  position=AB
  printf '%s\t%s\t%s\t%s\tcdra-heterogeneous-phase-v1\t%s\t%s\t%s\t%s' \
    "$comparison" "$pair" "$position" "$side" "$recipe" "$occupancy" \
    "$reuse" "$variant" >> "$raw"
  printf '\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t1\t%s\t%s\t%s\t%s' \
    "$operations" "$elapsed" "$groups" "$objects" "$object_bytes" \
    "$payload" "$padding" "$alignment" "$inner" "$allocations" \
    "$allocations" "$recycles" >> "$raw"
  printf '\t4096\t%s\t%s\t%s\t1\t0\t%s\t1\t1\t1\t224\t64\t%s\t%s\t%s' \
    "$object_bytes" "$ratio" "$allocations" "$allocations" \
    "$phase_bytes" "$view_bytes" "$bump_bytes" >> "$raw"
  printf '\t%s\t0\t%s\t0\t0\t0\t1\t1\t2\n' \
    "$lifetimes" "$lifetimes" >> "$raw"
}

for recipe in dense padded; do
  for occupancy in half high; do
    for reuse in 1 4 16; do
      for topology in packed frontier; do
        emit phase_reenter "$recipe" "$occupancy" "$reuse" "$topology" A
        emit phase_reenter "$recipe" "$occupancy" "$reuse" "$topology" B
        emit phase_bump "$recipe" "$occupancy" "$reuse" "$topology" A
        emit phase_bump "$recipe" "$occupancy" "$reuse" "$topology" B
        emit reenter_bump "$recipe" "$occupancy" "$reuse" "$topology" A
        emit reenter_bump "$recipe" "$occupancy" "$reuse" "$topology" B
      done
    done
  done
done
for recipe in dense padded; do
  for topology in packed frontier; do
    emit isolation_bump_reenter "$recipe" high 4 "$topology" A
    emit isolation_bump_reenter "$recipe" high 4 "$topology" B
  done
done

run_analyzer() {
  input=$1 stem=$2
  CDRA_HET_TEST_SAMPLES=1 "$analyzer" "$input" \
    "$temporary_dir/$stem-summary.tsv" "$temporary_dir/$stem-comparisons.tsv" \
    "$temporary_dir/$stem-assessment.tsv"
}

expect_failure() {
  input=$1 stem=$2 message=$3
  if run_analyzer "$input" "$stem" >/dev/null 2>&1; then
    echo "$message unexpectedly passed" >&2
    exit 1
  fi
}

run_analyzer "$raw" valid
grep -q '^decision[[:space:]]*retain$' "$temporary_dir/valid-assessment.tsv"

duplicate=$temporary_dir/duplicate.tsv
{ sed -n '1,2p' "$raw"; sed -n '2p' "$raw"; sed -n '3,$p' "$raw"; } > "$duplicate"
expect_failure "$duplicate" duplicate "duplicate sample mutation"

bad_schema=$temporary_dir/bad-schema.tsv
sed '1s/schema/broken_schema/' "$raw" > "$bad_schema"
expect_failure "$bad_schema" bad-schema "schema mutation"

bad_padding=$temporary_dir/bad-padding.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 {$16 = 1} {print}' "$raw" > "$bad_padding"
expect_failure "$bad_padding" bad-padding "padding mutation"

bad_capacity=$temporary_dir/bad-capacity.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 {$25 = 999} {print}' "$raw" > "$bad_capacity"
expect_failure "$bad_capacity" bad-capacity "capacity mutation"

bad_state=$temporary_dir/bad-state.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 {$35 = 104} {print}' "$raw" > "$bad_state"
expect_failure "$bad_state" bad-state "state-size mutation"

bad_lifetime=$temporary_dir/bad-lifetime.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 {$40 = $40 - 1} {print}' "$raw" > "$bad_lifetime"
expect_failure "$bad_lifetime" bad-lifetime "lifetime mutation"

bad_copy=$temporary_dir/bad-copy.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 {$39 = 1} {print}' "$raw" > "$bad_copy"
expect_failure "$bad_copy" bad-copy "copy mutation"

bad_address=$temporary_dir/bad-address.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 {$41 = 1} {print}' "$raw" > "$bad_address"
expect_failure "$bad_address" bad-address "address mutation"

bad_global=$temporary_dir/bad-global.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 {$43 = 1} {print}' "$raw" > "$bad_global"
expect_failure "$bad_global" bad-global "global-state mutation"

bad_work=$temporary_dir/bad-work.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 {$20 = $20 + 1} {print}' "$raw" > "$bad_work"
expect_failure "$bad_work" bad-work "allocator-work mutation"

bad_recovery=$temporary_dir/bad-recovery.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 {$44 = 0} {print}' "$raw" > "$bad_recovery"
expect_failure "$bad_recovery" bad-recovery "recovery mutation"

bad_timing=$temporary_dir/bad-timing.tsv
awk -F '\t' -v OFS='\t' '
  NR == 1 {print; next}
  $1 == "phase_reenter" && $8 == 16 && $4 == "A" {$11 = $10 * 3900}
  {print}
' "$raw" > "$bad_timing"
expect_failure "$bad_timing" bad-timing "reuse-16 retention timing mutation"

bad_reuse1=$temporary_dir/bad-reuse1.tsv
awk -F '\t' -v OFS='\t' '
  NR == 1 {print; next}
  $1 == "phase_reenter" && $8 == 1 && $4 == "A" {$11 = $10 * 130}
  {print}
' "$raw" > "$bad_reuse1"
expect_failure "$bad_reuse1" bad-reuse1 "reuse-1 retention timing mutation"

bad_reuse4=$temporary_dir/bad-reuse4.tsv
awk -F '\t' -v OFS='\t' '
  NR == 1 {print; next}
  $1 == "phase_reenter" && $8 == 4 && $4 == "A" {$11 = $10 * 700}
  {print}
' "$raw" > "$bad_reuse4"
expect_failure "$bad_reuse4" bad-reuse4 "reuse-4 retention timing mutation"

bad_tax=$temporary_dir/bad-tax.tsv
awk -F '\t' -v OFS='\t' '
  NR == 1 {print; next}
  $1 == "phase_bump" && $8 == 16 && $4 == "A" {$11 = $10 * 10000}
  {print}
' "$raw" > "$bad_tax"
expect_failure "$bad_tax" bad-tax "typed-overhead timing mutation"

bad_isolation=$temporary_dir/bad-isolation.tsv
awk -F '\t' -v OFS='\t' '
  NR == 1 {print; next}
  $1 == "isolation_bump_reenter" && $4 == "A" {$11 = $10 * 130}
  {print}
' "$raw" > "$bad_isolation"
expect_failure "$bad_isolation" bad-isolation "isolation timing mutation"

noisy=$temporary_dir/noisy.tsv
awk -F '\t' -v OFS='\t' '
  NR == 1 {print; next}
  {
    original_pair=$2; original_position=$3; original_elapsed=$11
    $2=1; $3="AB"; print
    $2=2; $3="BA"; $11=original_elapsed * 100; print
    $2=3; $3="AB"; $11=original_elapsed * 3; print
    $2=original_pair; $3=original_position; $11=original_elapsed
  }
' "$raw" > "$noisy"
if CDRA_HET_TEST_SAMPLES=3 "$analyzer" "$noisy" \
    "$temporary_dir/noisy-summary.tsv" "$temporary_dir/noisy-comparisons.tsv" \
    "$temporary_dir/noisy-assessment.tsv" >/dev/null 2>&1; then
  echo "noise mutation unexpectedly passed" >&2
  exit 1
fi

missing=$temporary_dir/missing.tsv
sed '2d' "$raw" > "$missing"
expect_failure "$missing" missing "missing sample mutation"

echo "cdra heterogeneous-phase analyzer tests passed"
