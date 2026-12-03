#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_compiled_motif_confirmation.sh
temporary=$(mktemp -d "${TMPDIR:-/tmp}/ogi-compiled-motif-confirmation-analyzer.XXXXXX")
trap 'rm -r -- "$temporary"' EXIT HUP INT TERM

header='comparison\tround\tpair\tposition\tside\trequested_cpu\tfrequency_before_khz\tfrequency_after_khz\tschema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\tsegment_count\tgroup_count\trepeat_blocks\tobject_count\tobject_bytes\trequired_bytes\tpadding_bytes\trequired_alignment\tcaller_bytes\tinner_generations\tbind_calls\tunbind_calls\trecycle_calls\ttyped_accesses\tmotif_iterations\ttransaction_calls\tclosure_calls\tstate_commits\ttyped_state_bytes\taccess_bytes\tgroup_view_bytes\tmotif_view_bytes\tborrowed_region_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\tstable_address_failures\tlive_value_failures\tguard_failures\tchecksum\ttimer_boundaries\tcpu_start\tcpu_end\tvoluntary_context_switches\tinvoluntary_context_switches\tcalibration_ticks\tcalibration_ns'

emit_row() {
  comparison=$1 round=$2 pair=$3 position=$4 side=$5 recipe=$6
  occupancy=$7 reuse=$8 variant=$9 time=${10} output=${11} caller=${12}
  scale=$((caller / 4096)) operations=20 high=0
  [ "$occupancy" = high ] && high=1
  if [ "$recipe" = dense ]; then
    groups=3 segments=3 repeat=0 padding=0 alignment=8
    if [ "$occupancy" = half ]; then
      objects=$((26 * scale)); object_bytes=$((2048 * scale)); required=$((2048 * scale))
    else
      objects=$((45 * scale)); object_bytes=$((3200 * scale)); required=$((3200 * scale))
    fi
  else
    groups=$((16 * scale + high)) segments=$((1 + high))
    repeat=$((8 * scale)) padding=$((960 * scale)) alignment=128
    if [ "$occupancy" = half ]; then
      objects=$((16 * scale)); object_bytes=$((1088 * scale)); required=$((2048 * scale))
    else
      objects=$((34 * scale)); object_bytes=$((2240 * scale)); required=$((3200 * scale))
    fi
  fi
  inner=$((operations * reuse))
  binds=0 unbinds=0 recycles=0 typed=0 motif_iterations=0
  transactions=0 closures=0 commits=0 state=0 access=0 group_view=0
  motif_view=0 bump=0
  case "$variant" in
    motif_retained)
      binds=$operations unbinds=$operations recycles=$inner
      typed=$((inner * groups)) transactions=$inner closures=$inner commits=$inner
      state=24 access=8 group_view=16 motif_view=24
      [ "$recipe" = padded ] && motif_iterations=$((inner * repeat)) ;;
    motif_rebind)
      binds=$inner unbinds=$inner typed=$((inner * groups))
      transactions=$inner closures=$inner commits=$inner
      state=24 access=8 group_view=16 motif_view=24
      [ "$recipe" = padded ] && motif_iterations=$((inner * repeat)) ;;
    recipe_retained)
      segments=$groups repeat=0 binds=$operations unbinds=$operations
      recycles=$inner typed=$((inner * groups)) transactions=$inner
      closures=$inner commits=$inner state=24 access=8 group_view=16 ;;
    manual_direct) segments=0 repeat=0 ;;
    manual_bump) segments=0 repeat=0 bump=24 ;;
  esac
  lifetimes=$((inner * objects)) elapsed=$((operations * time))
  printf '%s\t%s\t%s\t%s\t%s\t0\t3000000\t3000000' \
    "$comparison" "$round" "$pair" "$position" "$side" >> "$output"
  printf '\tcompiled-motif-confirmation-v2\t%s\t%s\t%s\t%s' \
    "$recipe" "$occupancy" "$reuse" "$variant" >> "$output"
  printf '\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s' \
    "$operations" "$elapsed" "$segments" "$groups" "$repeat" "$objects" \
    "$object_bytes" "$required" "$padding" "$alignment" "$caller" "$inner" \
    "$binds" >> "$output"
  printf '\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t32\t%s' \
    "$unbinds" "$recycles" "$typed" "$motif_iterations" "$transactions" \
    "$closures" "$commits" "$state" "$access" "$group_view" "$motif_view" \
    "$bump" >> "$output"
  printf '\t%s\t0\t%s\t0\t0\t0\t1\t2\t0\t0\t0\t0\t24000000\t10000000\n' \
    "$lifetimes" "$lifetimes" >> "$output"
}

variant_for() {
  case "$1:$2" in
    motif_direct:A|motif_bump:A|motif_recipe:A|motif_rebind:A) printf '%s\n' motif_retained ;;
    motif_direct:B|isolation_manual_direct:A|isolation_manual_direct:B) printf '%s\n' manual_direct ;;
    motif_bump:B) printf '%s\n' manual_bump ;;
    motif_recipe:B) printf '%s\n' recipe_retained ;;
    motif_rebind:B) printf '%s\n' motif_rebind ;;
  esac
}

time_for() {
  if [ "$2" = A ] && [ "$1" != isolation_manual_direct ]; then
    if [ "$test_caller" -eq 16384 ]; then printf '%s\n' 880000
    else printf '%s\n' 900000
    fi
  else
    printf '%s\n' 1000000
  fi
}

emit_comparison_rounds() {
  output=$1 caller=$2 comparison=$3 recipe=$4 occupancy=$5 reuse=$6
  for round in 1 2; do
    if [ "$round" -eq 1 ]; then pair=1 position=AB
    else pair=16 position=BA
    fi
    for side in A B; do
      emit_row "$comparison" "$round" "$pair" "$position" "$side" "$recipe" \
        "$occupancy" "$reuse" "$(variant_for "$comparison" "$side")" \
        "$(time_for "$comparison" "$side")" "$output" "$caller"
    done
  done
}

build_matrix() {
  output=$1 test_caller=$2
  printf '%b\n' "$header" > "$output"
  for comparison in motif_direct motif_rebind; do
    for recipe in dense padded; do
      for occupancy in half high; do
        for reuse in 1 4 16; do
          emit_comparison_rounds "$output" "$test_caller" "$comparison" \
            "$recipe" "$occupancy" "$reuse"
        done
      done
    done
  done
  for comparison in motif_bump motif_recipe; do
    for recipe in dense padded; do
      for occupancy in half high; do
        emit_comparison_rounds "$output" "$test_caller" "$comparison" \
          "$recipe" "$occupancy" 16
      done
    done
  done
  for recipe in dense padded; do
    emit_comparison_rounds "$output" "$test_caller" isolation_manual_direct \
      "$recipe" high 4
  done
}

run_analyzer() {
  input=$1 stem=$2
  COMPILED_MOTIF_CONFIRMATION_TEST_SAMPLES=${3:-1} \
    "$analyzer" "$input" "$temporary/$stem-summary.tsv" \
      "$temporary/$stem-comparisons.tsv" "$temporary/$stem-assessment.tsv"
}

valid4=$temporary/valid4.tsv
valid16=$temporary/valid16.tsv
build_matrix "$valid4" 4096
build_matrix "$valid16" 16384
run_analyzer "$valid4" valid4
run_analyzer "$valid16" valid16
grep -q '^decision[[:space:]]*retain$' "$temporary/valid4-assessment.tsv"
grep -q '^decision[[:space:]]*retain$' "$temporary/valid16-assessment.tsv"

expect_stop() {
  input=$1 stem=$2 status=0
  run_analyzer "$input" "$stem" || status=$?
  [ "$status" -eq 4 ]
  grep -q '^decision[[:space:]]*stop$' "$temporary/$stem-assessment.tsv"
}

expect_retry() {
  input=$1 stem=$2 status=0
  run_analyzer "$input" "$stem" || status=$?
  [ "$status" -eq 5 ]
  grep -q '^decision[[:space:]]*retry$' "$temporary/$stem-assessment.tsv"
}

awk -F '\t' -v OFS='\t' 'NR == 2 {$41 = 1} {print}' "$valid4" > "$temporary/copy.tsv"
expect_stop "$temporary/copy.tsv" copy
awk -F '\t' -v OFS='\t' 'NR == 2 {$34 = 40} {print}' "$valid4" > "$temporary/state.tsv"
expect_stop "$temporary/state.tsv" state
awk -F '\t' -v OFS='\t' 'NR == 2 {$35 = 16} {print}' "$valid4" > "$temporary/access.tsv"
expect_stop "$temporary/access.tsv" access
awk -F '\t' -v OFS='\t' 'NR == 2 {$21 += 1} {print}' "$valid4" > "$temporary/layout.tsv"
expect_stop "$temporary/layout.tsv" layout
awk -F '\t' -v OFS='\t' 'NR == 2 {$29 += 1} {print}' "$valid4" > "$temporary/work.tsv"
expect_stop "$temporary/work.tsv" work
awk -F '\t' -v OFS='\t' 'NR == 2 {$32 -= 1} {print}' "$valid4" > "$temporary/closure.tsv"
expect_stop "$temporary/closure.tsv" closure

awk -F '\t' -v OFS='\t' '$1 == "motif_direct" && $5 == "A" {$15 *= 2} {print}' "$valid4" > "$temporary/direct.tsv"
expect_stop "$temporary/direct.tsv" direct
awk -F '\t' -v OFS='\t' '$1 == "motif_bump" && $5 == "A" {$15 *= 2} {print}' "$valid4" > "$temporary/bump.tsv"
expect_stop "$temporary/bump.tsv" bump
awk -F '\t' -v OFS='\t' '$1 == "motif_recipe" && $5 == "A" && $10 == "padded" {$15 *= 2} {print}' "$valid4" > "$temporary/recipe.tsv"
expect_stop "$temporary/recipe.tsv" recipe
awk -F '\t' -v OFS='\t' '$1 == "motif_recipe" && $5 == "A" && $10 == "padded" {$15 = $14 * 1000000} {print}' "$valid16" > "$temporary/compression16.tsv"
expect_stop "$temporary/compression16.tsv" compression16
awk -F '\t' -v OFS='\t' '$1 == "isolation_manual_direct" && $5 == "A" {$15 = $14 * 1200000} {print}' "$valid4" > "$temporary/isolation.tsv"
expect_stop "$temporary/isolation.tsv" isolation

awk -F '\t' -v OFS='\t' '$1 == "motif_direct" && $5 == "A" && $2 == 2 && $10 == "dense" && $11 == "half" && $12 == 1 {$15 = int($15 * 1.06)} {print}' "$valid4" > "$temporary/drift.tsv"
expect_stop "$temporary/drift.tsv" drift
grep -q '[[:space:]]drift$' "$temporary/drift-comparisons.tsv"
awk -F '\t' -v OFS='\t' 'NR == 2 {$51 = 2} {print}' "$valid4" > "$temporary/scheduler.tsv"
expect_stop "$temporary/scheduler.tsv" scheduler
grep -q '[[:space:]]scheduler$' "$temporary/scheduler-comparisons.tsv"
awk -F '\t' -v OFS='\t' 'NR == 2 {$52 *= 2} {print}' "$valid4" > "$temporary/calibration.tsv"
expect_stop "$temporary/calibration.tsv" calibration
grep -q '[[:space:]]calibration$' "$temporary/calibration-comparisons.tsv"

sed '$d' "$valid4" > "$temporary/missing.tsv"
expect_retry "$temporary/missing.tsv" missing
awk -F '\t' -v OFS='\t' 'NR == 2 {$48 = 1} {print}' "$valid4" > "$temporary/cpu.tsv"
expect_retry "$temporary/cpu.tsv" cpu
awk -F '\t' -v OFS='\t' 'NR == 2 {$7 = 0} {print}' "$valid4" > "$temporary/frequency.tsv"
expect_retry "$temporary/frequency.tsv" frequency
awk -F '\t' -v OFS='\t' 'NR == 2 {$15 = 1} {print}' "$valid4" > "$temporary/short.tsv"
expect_retry "$temporary/short.tsv" short

cp "$valid4" "$temporary/duplicate.tsv"
sed -n '2p' "$valid4" >> "$temporary/duplicate.tsv"
status=0
run_analyzer "$temporary/duplicate.tsv" duplicate || status=$?
[ "$status" -eq 3 ]

noise=$temporary/noise.tsv
printf '%b\n' "$header" > "$noise"
test_caller=4096
for round in 1 2; do
  if [ "$round" -eq 1 ]; then pairs='1 3 5'; else pairs='16 18 20'; fi
  index=0
  for pair in $pairs; do
    index=$((index + 1))
    if [ $((pair % 2)) -eq 1 ]; then position=AB; else position=BA; fi
    case "$index" in 1) candidate_time=900000 ;; 2) candidate_time=1000000 ;; *) candidate_time=1100000 ;; esac
    emit_row motif_direct "$round" "$pair" "$position" A dense half 1 \
      motif_retained "$candidate_time" "$noise" 4096
    emit_row motif_direct "$round" "$pair" "$position" B dense half 1 \
      manual_direct 2000000 "$noise" 4096
  done
done
status=0
COMPILED_MOTIF_CONFIRMATION_TEST_MATRIX=0 \
COMPILED_MOTIF_CONFIRMATION_TEST_SAMPLES=3 \
  "$analyzer" "$noise" "$temporary/noise-summary.tsv" \
    "$temporary/noise-comparisons.tsv" "$temporary/noise-assessment.tsv" || status=$?
[ "$status" -eq 4 ]
grep -q '[[:space:]]noisy$' "$temporary/noise-comparisons.tsv"

printf 'bad\theader\n' > "$temporary/header.tsv"
status=0
run_analyzer "$temporary/header.tsv" header || status=$?
[ "$status" -eq 3 ]

echo "compiled motif confirmation analyzer tests passed"
