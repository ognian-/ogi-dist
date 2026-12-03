#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_compiled_storage_phase.sh
temporary=$(mktemp -d "${TMPDIR:-/tmp}/ogi-compiled-phase-analyzer.XXXXXX")
trap 'rm -r -- "$temporary"' EXIT HUP INT TERM

header='comparison\tpair\tposition\tside\tschema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\tgroup_count\tobject_count\tobject_bytes\trequired_bytes\tpadding_bytes\trequired_alignment\tcaller_bytes\tinner_generations\tbind_calls\tunbind_calls\trecycle_calls\ttyped_state_bytes\tview_bytes\tborrowed_region_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\tstable_address_failures\tlive_value_failures\tguard_failures\tchecksum\ttimer_boundaries'
valid=$temporary/valid.tsv
printf '%b\n' "$header" > "$valid"

emit_row() {
  comparison=$1 pair=$2 position=$3 side=$4 recipe=$5 occupancy=$6 reuse=$7
  variant=$8 time=$9 output=${10}
  scale=1 caller=4096 operations=10
  if [ "$recipe" = dense ]; then
    groups=3 padding=0 alignment=8
    if [ "$occupancy" = half ]; then objects=26 object_bytes=2048 required=2048
    else objects=45 object_bytes=3200 required=3200
    fi
  else
    padding=960 alignment=128
    if [ "$occupancy" = half ]; then
      groups=16 objects=16 object_bytes=1088 required=2048
    else
      groups=17 objects=34 object_bytes=2240 required=3200
    fi
  fi
  inner=$((operations * reuse))
  binds=0 unbinds=0 recycles=0 state=0 view=0 bump=0
  case "$variant" in
    compiled_retained)
      binds=$operations unbinds=$operations recycles=$inner state=32 view=16 ;;
    compiled_rebind)
      binds=$inner unbinds=$inner state=32 view=16 ;;
    manual_bump) bump=24 ;;
  esac
  lifetimes=$((inner * objects))
  elapsed=$((operations * time))
  printf '%s\t%s\t%s\t%s\tcompiled-storage-phase-v1\t%s\t%s\t%s\t%s' \
    "$comparison" "$pair" "$position" "$side" "$recipe" "$occupancy" \
    "$reuse" "$variant" >> "$output"
  printf '\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s' \
    "$operations" "$elapsed" "$groups" "$objects" "$object_bytes" \
    "$required" "$padding" "$alignment" "$caller" "$inner" "$binds" \
    "$unbinds" "$recycles" >> "$output"
  printf '\t%s\t%s\t32\t%s\t%s\t0\t%s\t0\t0\t0\t1\t2\n' \
    "$state" "$view" "$bump" "$lifetimes" "$lifetimes" >> "$output"
}

variant_for() {
  case "$1:$2" in
    compiled_direct:A|compiled_bump:A|compiled_rebind:A)
      printf '%s\n' compiled_retained ;;
    compiled_direct:B|isolation_manual_direct:A|isolation_manual_direct:B)
      printf '%s\n' manual_direct ;;
    compiled_bump:B) printf '%s\n' manual_bump ;;
    compiled_rebind:B) printf '%s\n' compiled_rebind ;;
  esac
}

time_for() {
  case "$1:$2" in
    compiled_bump:A|compiled_rebind:A) printf '%s\n' 900 ;;
    *) printf '%s\n' 1000 ;;
  esac
}

for comparison in compiled_direct compiled_rebind; do
  for recipe in dense padded; do
    for occupancy in half high; do
      for reuse in 1 4 16; do
        for side in A B; do
          variant=$(variant_for "$comparison" "$side")
          time=$(time_for "$comparison" "$side")
          emit_row "$comparison" 1 AB "$side" "$recipe" "$occupancy" \
            "$reuse" "$variant" "$time" "$valid"
        done
      done
    done
  done
done
for recipe in dense padded; do
  for occupancy in half high; do
    for side in A B; do
      variant=$(variant_for compiled_bump "$side")
      time=$(time_for compiled_bump "$side")
      emit_row compiled_bump 1 AB "$side" "$recipe" "$occupancy" 16 \
        "$variant" "$time" "$valid"
    done
  done
  for side in A B; do
    variant=$(variant_for isolation_manual_direct "$side")
    emit_row isolation_manual_direct 1 AB "$side" "$recipe" high 4 \
      "$variant" 1000 "$valid"
  done
done

run_analyzer() {
  input=$1 stem=$2
  COMPILED_PHASE_TEST_SAMPLES=${3:-1} \
    "$analyzer" "$input" "$temporary/$stem-summary.tsv" \
      "$temporary/$stem-comparisons.tsv" "$temporary/$stem-assessment.tsv"
}

run_analyzer "$valid" valid
grep -q '^decision[[:space:]]*retain$' "$temporary/valid-assessment.tsv"

expect_stop() {
  input=$1 stem=$2
  status=0
  run_analyzer "$input" "$stem" || status=$?
  [ "$status" -eq 4 ]
  grep -q '^decision[[:space:]]*stop$' "$temporary/$stem-assessment.tsv"
}

awk -F '\t' -v OFS='\t' 'NR == 2 {$28 = 1} {print}' "$valid" > "$temporary/copy.tsv"
expect_stop "$temporary/copy.tsv" copy

awk -F '\t' -v OFS='\t' 'NR == 2 {$23 = 40} {print}' "$valid" > "$temporary/state.tsv"
expect_stop "$temporary/state.tsv" state

awk -F '\t' -v OFS='\t' 'NR == 2 {$15 += 1} {print}' "$valid" > "$temporary/layout.tsv"
expect_stop "$temporary/layout.tsv" layout

awk -F '\t' -v OFS='\t' '
  $1 == "compiled_direct" && $4 == "A" && !done {$11 *= 2; done=1}
  {print}
' "$valid" > "$temporary/direct.tsv"
expect_stop "$temporary/direct.tsv" direct

awk -F '\t' -v OFS='\t' '
  $1 == "compiled_bump" && $4 == "A" && !done {$11 = $10 * 1200; done=1}
  {print}
' "$valid" > "$temporary/bump.tsv"
expect_stop "$temporary/bump.tsv" bump

awk -F '\t' -v OFS='\t' '
  $1 == "isolation_manual_direct" && $4 == "A" && !done {
    $11 = $10 * 1100; done=1
  }
  {print}
' "$valid" > "$temporary/isolation.tsv"
expect_stop "$temporary/isolation.tsv" isolation

sed '$d' "$valid" > "$temporary/missing.tsv"
expect_stop "$temporary/missing.tsv" missing

cp "$valid" "$temporary/duplicate.tsv"
sed -n '2p' "$valid" >> "$temporary/duplicate.tsv"
status=0
run_analyzer "$temporary/duplicate.tsv" duplicate || status=$?
[ "$status" -eq 3 ]

noise=$temporary/noise.tsv
printf '%b\n' "$header" > "$noise"
for pair in 1 2 3; do
  if [ $((pair % 2)) -eq 1 ]; then position=AB; else position=BA; fi
  case "$pair" in 1) candidate_time=1000 ;; 2) candidate_time=1500 ;; *) candidate_time=2000 ;; esac
  emit_row compiled_direct "$pair" "$position" A dense half 1 \
    compiled_retained "$candidate_time" "$noise"
  emit_row compiled_direct "$pair" "$position" B dense half 1 \
    manual_direct 1000 "$noise"
done
status=0
COMPILED_PHASE_TEST_MATRIX=0 COMPILED_PHASE_TEST_SAMPLES=3 \
  "$analyzer" "$noise" "$temporary/noise-summary.tsv" \
    "$temporary/noise-comparisons.tsv" "$temporary/noise-assessment.tsv" || \
  status=$?
[ "$status" -eq 4 ]
grep -q '[[:space:]]noisy$' "$temporary/noise-comparisons.tsv"

printf 'bad\theader\n' > "$temporary/header.tsv"
status=0
run_analyzer "$temporary/header.tsv" header || status=$?
[ "$status" -eq 3 ]

echo "compiled storage phase analyzer tests passed"
