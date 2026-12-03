#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_compiled_motif_transaction.sh
temporary=$(mktemp -d "${TMPDIR:-/tmp}/ogi-compiled-motif-analyzer.XXXXXX")
trap 'rm -r -- "$temporary"' EXIT HUP INT TERM

header='comparison\tpair\tposition\tside\tschema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\tsegment_count\tgroup_count\trepeat_blocks\tobject_count\tobject_bytes\trequired_bytes\tpadding_bytes\trequired_alignment\tcaller_bytes\tinner_generations\tbind_calls\tunbind_calls\trecycle_calls\ttyped_accesses\tmotif_iterations\ttransaction_calls\tclosure_calls\tstate_commits\ttyped_state_bytes\taccess_bytes\tgroup_view_bytes\tmotif_view_bytes\tborrowed_region_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\tstable_address_failures\tlive_value_failures\tguard_failures\tchecksum\ttimer_boundaries'

emit_row() {
  comparison=$1 pair=$2 position=$3 side=$4 recipe=$5 occupancy=$6 reuse=$7
  variant=$8 time=$9 output=${10} caller=${11}
  scale=$((caller / 4096)) operations=10 high=0
  [ "$occupancy" = high ] && high=1
  if [ "$recipe" = dense ]; then
    groups=3 segments=3 repeat=0 padding=0 alignment=8
    if [ "$occupancy" = half ]; then objects=$((26 * scale)); object_bytes=$((2048 * scale)); required=$((2048 * scale))
    else objects=$((45 * scale)); object_bytes=$((3200 * scale)); required=$((3200 * scale))
    fi
  else
    groups=$((16 * scale + high)) segments=$((1 + high)) repeat=$((8 * scale))
    padding=$((960 * scale)) alignment=128
    if [ "$occupancy" = half ]; then objects=$((16 * scale)); object_bytes=$((1088 * scale)); required=$((2048 * scale))
    else objects=$((34 * scale)); object_bytes=$((2240 * scale)); required=$((3200 * scale))
    fi
  fi
  inner=$((operations * reuse))
  binds=0 unbinds=0 recycles=0 typed=0 motif_iterations=0
  transactions=0 closures=0 commits=0 state=0 access=0 group_view=0 motif_view=0 bump=0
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
      segments=$groups repeat=0 binds=$operations unbinds=$operations recycles=$inner
      typed=$((inner * groups)) transactions=$inner closures=$inner commits=$inner
      state=24 access=8 group_view=16 motif_view=0 ;;
    manual_direct) segments=0 repeat=0 ;;
    manual_bump) segments=0 repeat=0 bump=24 ;;
  esac
  lifetimes=$((inner * objects)) elapsed=$((operations * time))
  printf '%s\t%s\t%s\t%s\tcompiled-motif-transaction-v1\t%s\t%s\t%s\t%s' \
    "$comparison" "$pair" "$position" "$side" "$recipe" "$occupancy" "$reuse" "$variant" >> "$output"
  printf '\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s' \
    "$operations" "$elapsed" "$segments" "$groups" "$repeat" "$objects" "$object_bytes" "$required" "$padding" "$alignment" "$caller" "$inner" "$binds" "$unbinds" "$recycles" "$typed" "$motif_iterations" "$transactions" "$closures" "$commits" >> "$output"
  printf '\t%s\t%s\t%s\t%s\t32\t%s\t%s\t0\t%s\t0\t0\t0\t1\t2\n' \
    "$state" "$access" "$group_view" "$motif_view" "$bump" "$lifetimes" "$lifetimes" >> "$output"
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
    if [ "$test_caller" -eq 16384 ]; then printf '%s\n' 880; else printf '%s\n' 900; fi
  else
    printf '%s\n' 1000
  fi
}

build_matrix() {
  output=$1 test_caller=$2
  printf '%b\n' "$header" > "$output"
  for comparison in motif_direct motif_rebind; do
    for recipe in dense padded; do for occupancy in half high; do for reuse in 1 4 16; do
      for side in A B; do
        emit_row "$comparison" 1 AB "$side" "$recipe" "$occupancy" "$reuse" \
          "$(variant_for "$comparison" "$side")" \
          "$(time_for "$comparison" "$side")" "$output" "$test_caller"
      done
    done; done; done
  done
  for comparison in motif_bump motif_recipe; do
    for recipe in dense padded; do for occupancy in half high; do for side in A B; do
      emit_row "$comparison" 1 AB "$side" "$recipe" "$occupancy" 16 \
        "$(variant_for "$comparison" "$side")" \
        "$(time_for "$comparison" "$side")" "$output" "$test_caller"
    done; done; done
  done
  for recipe in dense padded; do for side in A B; do
    emit_row isolation_manual_direct 1 AB "$side" "$recipe" high 4 \
      "$(variant_for isolation_manual_direct "$side")" 1000 "$output" "$test_caller"
  done; done
}

run_analyzer() {
  input=$1 stem=$2
  COMPILED_MOTIF_TRANSACTION_TEST_SAMPLES=${3:-1} \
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

awk -F '\t' -v OFS='\t' 'NR == 2 {$37 = 1} {print}' "$valid4" > "$temporary/copy.tsv"
expect_stop "$temporary/copy.tsv" copy
awk -F '\t' -v OFS='\t' 'NR == 2 {$30 = 40} {print}' "$valid4" > "$temporary/state.tsv"
expect_stop "$temporary/state.tsv" state
awk -F '\t' -v OFS='\t' 'NR == 2 {$31 = 16} {print}' "$valid4" > "$temporary/access.tsv"
expect_stop "$temporary/access.tsv" access
awk -F '\t' -v OFS='\t' 'NR == 2 {$17 += 1} {print}' "$valid4" > "$temporary/layout.tsv"
expect_stop "$temporary/layout.tsv" layout
awk -F '\t' -v OFS='\t' 'NR == 2 {$25 += 1} {print}' "$valid4" > "$temporary/work.tsv"
expect_stop "$temporary/work.tsv" work
awk -F '\t' -v OFS='\t' 'NR == 2 {$28 -= 1} {print}' "$valid4" > "$temporary/closure.tsv"
expect_stop "$temporary/closure.tsv" closure
awk -F '\t' -v OFS='\t' '$1 == "motif_direct" && $4 == "A" && !done {$11 *= 2; done=1} {print}' "$valid4" > "$temporary/direct.tsv"
expect_stop "$temporary/direct.tsv" direct
awk -F '\t' -v OFS='\t' '$1 == "motif_bump" && $4 == "A" && !done {$11 = $10 * 1300; done=1} {print}' "$valid4" > "$temporary/bump.tsv"
expect_stop "$temporary/bump.tsv" bump
awk -F '\t' -v OFS='\t' '$1 == "motif_recipe" && $4 == "A" && $6 == "padded" && !done {$11 = $10 * 1100; done=1} {print}' "$valid4" > "$temporary/recipe.tsv"
expect_stop "$temporary/recipe.tsv" recipe
awk -F '\t' -v OFS='\t' '$1 == "motif_recipe" && $4 == "A" && $6 == "padded" && !done {$11 = $10 * 1000; done=1} {print}' "$valid16" > "$temporary/compression16.tsv"
expect_stop "$temporary/compression16.tsv" compression16
awk -F '\t' -v OFS='\t' '$1 == "isolation_manual_direct" && $4 == "A" && !done {$11 = $10 * 1100; done=1} {print}' "$valid4" > "$temporary/isolation.tsv"
expect_stop "$temporary/isolation.tsv" isolation

sed '$d' "$valid4" > "$temporary/missing.tsv"
expect_stop "$temporary/missing.tsv" missing
cp "$valid4" "$temporary/duplicate.tsv"
sed -n '2p' "$valid4" >> "$temporary/duplicate.tsv"
status=0
run_analyzer "$temporary/duplicate.tsv" duplicate || status=$?
[ "$status" -eq 3 ]

noise=$temporary/noise.tsv
printf '%b\n' "$header" > "$noise"
test_caller=4096
for pair in 1 2 3; do
  if [ $((pair % 2)) -eq 1 ]; then position=AB; else position=BA; fi
  case "$pair" in 1) candidate_time=1000 ;; 2) candidate_time=1500 ;; *) candidate_time=2000 ;; esac
  emit_row motif_direct "$pair" "$position" A dense half 1 motif_retained "$candidate_time" "$noise" 4096
  emit_row motif_direct "$pair" "$position" B dense half 1 manual_direct 2000 "$noise" 4096
done
status=0
COMPILED_MOTIF_TRANSACTION_TEST_MATRIX=0 COMPILED_MOTIF_TRANSACTION_TEST_SAMPLES=3 \
  "$analyzer" "$noise" "$temporary/noise-summary.tsv" \
    "$temporary/noise-comparisons.tsv" "$temporary/noise-assessment.tsv" || status=$?
[ "$status" -eq 4 ]
grep -q '[[:space:]]noisy$' "$temporary/noise-comparisons.tsv"

printf 'bad\theader\n' > "$temporary/header.tsv"
status=0
run_analyzer "$temporary/header.tsv" header || status=$?
[ "$status" -eq 3 ]

echo "compiled motif transaction analyzer tests passed"
