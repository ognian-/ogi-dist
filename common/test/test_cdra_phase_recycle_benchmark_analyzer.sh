#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$repo_root/common/bench/analyze_cdra_phase_recycle.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-phase-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

header='comparison\tpair\tposition\tside\tschema\tworkload\tscale\toccupancy\treuse\tvariant\toperations\telapsed_ns\tenvelope_leaves\tlive_leaves\tsegment_count\tinner_cycles\tallocation_calls\trelease_calls\trecycle_calls\tpeak_reserved_bytes\tpeak_live_bytes\treserved_per_live_milli\tplan_attempts\tenvelope_visited_nodes\tfallback_visited_nodes\tclaim_preflight_nodes\tclaim_commit_nodes\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tdirectory_bytes\tallocator_bytes\tbuilder_bytes\tbump_bytes\toperation_constructors\toperation_copy_moves\toperation_destructors\tstable_address_failures\tlive_value_failures\tglobal_mutation_failures\tfull_recovery\tchecksum\ttimer_boundaries'

variant_for() {
  comparison=$1
  side=$2
  topology=$3
  case "$comparison:$side" in
    phase_rebuild:A|phase_exact:A|phase_bump:A) echo phase_$topology ;;
    phase_rebuild:B|isolation_rebuild:A|isolation_rebuild:B) echo rebuild_$topology ;;
    phase_exact:B) echo exact_$topology ;;
    phase_bump:B) echo bump_$topology ;;
    value_phase_rebuild:A) echo value_phase_$topology ;;
    value_phase_rebuild:B) echo value_rebuild_$topology ;;
  esac
}

phase_time() {
  comparison=$1
  side=$2
  reuse=$3
  case "$comparison:$side:$reuse" in
    phase_rebuild:A:*) echo 1000 ;;
    phase_rebuild:B:1) echo 1000 ;;
    phase_rebuild:B:4) echo 2000 ;;
    phase_rebuild:B:16) echo 4000 ;;
    phase_exact:A:*|phase_bump:A:*) echo 1000 ;;
    phase_exact:B:*) echo 1500 ;;
    phase_bump:B:*) echo 800 ;;
    isolation_rebuild:*) echo 1000 ;;
    value_phase_rebuild:A:*) echo 1000 ;;
    value_phase_rebuild:B:*) echo 3000 ;;
  esac
}

applicable() {
  case "$1" in
    phase_rebuild|phase_exact|phase_bump) return 0 ;;
    isolation_rebuild) [ "$3" = high ] && [ "$4" = 4 ] ;;
    value_phase_rebuild) [ "$3" = high ] && [ "$4" = 16 ] ;;
    *) return 1 ;;
  esac
}

emit_row() {
  comparison=$1
  pair=$2
  side=$3
  scale=$4
  occupancy=$5
  reuse=$6
  topology=$7
  elapsed_per_phase=$8
  position=BA
  if [ $((pair % 2)) -eq 1 ]; then position=AB; fi
  envelope=256
  live=128
  if [ "$scale" = standard ]; then envelope=2048; live=1024; fi
  if [ "$occupancy" = high ]; then
    if [ "$scale" = cache ]; then live=205; else live=1639; fi
  fi
  variant=$(variant_for "$comparison" "$side" "$topology")
  workload=byte
  segments=1
  operations=10
  inner=$((operations * reuse))
  allocations=$inner
  releases=$inner
  recycles=0
  peak_live=$((live * 4096))
  peak_reserved=$peak_live
  ratio=1000
  plans=0
  directory=128
  builder=0
  bump=0
  constructors=0
  destructors=0
  case "$variant" in
    phase_*)
      allocations=$operations; releases=$operations; recycles=$inner
      peak_reserved=$((envelope * 4096)); plans=$operations; builder=216
      if [ "$occupancy" = half ]; then ratio=2000
      elif [ "$scale" = cache ]; then ratio=1248
      else ratio=1249
      fi ;;
    rebuild_*) plans=$allocations; builder=216 ;;
    exact_*) ;;
    bump_*)
      allocations=$operations; releases=$operations; recycles=$inner
      peak_reserved=$((envelope * 4096)); directory=0; bump=24
      if [ "$occupancy" = half ]; then ratio=2000
      elif [ "$scale" = cache ]; then ratio=1248
      else ratio=1249
      fi ;;
    value_phase_*)
      workload=value; live=1; segments=1
      allocations=$operations; releases=$operations; recycles=$inner
      peak_live=68; peak_reserved=$((envelope * 4096))
      ratio=$((peak_reserved * 1000 / peak_live)); plans=$operations
      builder=216; constructors=$((inner * 17)); destructors=$constructors ;;
    value_rebuild_*)
      workload=value; live=1; segments=1
      peak_live=68; peak_reserved=$((envelope * 4096))
      ratio=$((peak_reserved * 1000 / peak_live)); plans=$allocations
      builder=216; constructors=$((inner * 17)); destructors=$constructors ;;
  esac
  if [ "$workload" = byte ] && [ "$segments" -eq 1 ]; then
    case "$variant:$occupancy:$scale" in
      rebuild_*:high:cache|exact_*:high:cache) segments=5 ;;
      rebuild_*:high:standard|exact_*:high:standard) segments=7 ;;
    esac
  fi
  elapsed=$((elapsed_per_phase * operations))
  printf '%s\t%s\t%s\t%s\tcdra-phase-recycle-v1\t%s\t%s\t%s\t%s\t%s' \
    "$comparison" "$pair" "$position" "$side" "$workload" "$scale" \
    "$occupancy" "$reuse" "$variant"
  printf '\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s' \
    "$operations" "$elapsed" "$envelope" "$live" "$segments" "$inner" \
    "$allocations" "$releases" "$recycles"
  printf '\t%s\t%s\t%s\t%s\t100\t0\t200\t200\t300\t100\t20\t20' \
    "$peak_reserved" "$peak_live" "$ratio" "$plans"
  printf '\t%s\t224\t%s\t%s\t%s\t0\t%s\t0\t0\t0\t1\t77\t2\n' \
    "$directory" "$builder" "$bump" "$constructors" "$destructors"
}

write_matrix() {
  output=$1
  printf '%b\n' "$header" > "$output"
  for comparison in phase_rebuild phase_exact phase_bump isolation_rebuild value_phase_rebuild; do
    for scale in cache standard; do
      for occupancy in half high; do
        for reuse in 1 4 16; do
          for topology in packed frontier; do
            if ! applicable "$comparison" "$scale" "$occupancy" "$reuse"; then
              continue
            fi
            for side in A B; do
              emit_row "$comparison" 1 "$side" "$scale" "$occupancy" \
                "$reuse" "$topology" \
                "$(phase_time "$comparison" "$side" "$reuse")" >> "$output"
            done
          done
        done
      done
    done
  done
}

analyze() {
  raw=$1
  stem=$2
  CDRA_PHASE_TEST_SAMPLES=1 "$analyzer" "$raw" \
    "$temporary_dir/$stem-summary.tsv" "$temporary_dir/$stem-comparisons.tsv" \
    "$temporary_dir/$stem-assessment.tsv"
}

expect_reject() {
  raw=$1
  stem=$2
  if analyze "$raw" "$stem" >/dev/null 2>&1; then
    echo "phase analyzer accepted invalid fixture: $stem" >&2
    exit 1
  fi
}

valid=$temporary_dir/valid.tsv
write_matrix "$valid"
analyze "$valid" valid
awk -F '\t' '$1 == "campaign" && $2 == "eligible" { ok = 1 }
               END { exit ok ? 0 : 1 }' \
  "$temporary_dir/valid-assessment.tsv"

schema=$temporary_dir/schema.tsv
awk -F '\t' -v OFS='\t' 'NR == 1 { $5 = "changed" } { print }' \
  "$valid" > "$schema"
expect_reject "$schema" schema

missing=$temporary_dir/missing.tsv
sed '$d' "$valid" > "$missing"
expect_reject "$missing" missing

duplicate=$temporary_dir/duplicate.tsv
sed -n '1,2p' "$valid" > "$duplicate"
sed -n '2p' "$valid" >> "$duplicate"
expect_reject "$duplicate" duplicate

for specification in \
  'address:39:1' \
  'value:40:1' \
  'global:41:1' \
  'recovery:42:0' \
  'allocator-layout:33:225' \
  'builder-layout:34:217' \
  'copy:37:1' \
  'lifetime:38:1' \
  'capacity:22:999' \
  'work:17:11'; do
  name=${specification%%:*}
  rest=${specification#*:}
  field=${rest%%:*}
  value=${rest#*:}
  mutated=$temporary_dir/$name.tsv
  awk -F '\t' -v OFS='\t' -v field="$field" -v value="$value" \
    'NR == 2 { $field = value } { print }' "$valid" > "$mutated"
  expect_reject "$mutated" "$name"
done

value_capacity=$temporary_dir/value-capacity.tsv
awk -F '\t' -v OFS='\t' \
  '$1 == "value_phase_rebuild" && $4 == "A" { $20 = 4096 } { print }' \
  "$valid" > "$value_capacity"
expect_reject "$value_capacity" value-capacity

# Each timing rule is fail-closed while a structurally valid stopped campaign
# remains a successful analyzer invocation.
for specification in \
  'phase_rebuild:1:1300' \
  'phase_rebuild:4:1900' \
  'phase_rebuild:16:2500' \
  'phase_bump:16:5000' \
  'isolation_rebuild:4:1200' \
  'value_phase_rebuild:16:2500'; do
  name=${specification%%:*}
  rest=${specification#*:}
  reuse=${rest%%:*}
  phase_ns=${rest#*:}
  mutated=$temporary_dir/timing-$name-$reuse.tsv
  awk -F '\t' -v OFS='\t' -v name="$name" -v reuse="$reuse" \
      -v elapsed="$((phase_ns * 10))" \
    '$1 == name && $4 == "A" && $9 == reuse { $12 = elapsed } { print }' \
    "$valid" > "$mutated"
  analyze "$mutated" "timing-$name-$reuse"
  awk -F '\t' '$1 == "campaign" && $2 == "stop" { ok = 1 }
                 END { exit ok ? 0 : 1 }' \
    "$temporary_dir/timing-$name-$reuse-assessment.tsv"
done

noisy=$temporary_dir/noisy.tsv
printf '%b\n' "$header" > "$noisy"
for pair in 1 2 3; do
  case "$pair" in 1) a=400 ;; 2) a=1000 ;; *) a=1600 ;; esac
  emit_row phase_rebuild "$pair" A cache half 4 packed "$a" >> "$noisy"
  emit_row phase_rebuild "$pair" B cache half 4 packed 2000 >> "$noisy"
done
CDRA_PHASE_TEST_SAMPLES=3 CDRA_PHASE_TEST_MATRIX=0 "$analyzer" "$noisy" \
  "$temporary_dir/noisy-summary.tsv" "$temporary_dir/noisy-comparisons.tsv" \
  "$temporary_dir/noisy-assessment.tsv"
awk -F '\t' '$1 == "campaign" && $2 == "stop" { ok = 1 }
               END { exit ok ? 0 : 1 }' \
  "$temporary_dir/noisy-assessment.tsv"

echo "CDRA phase-recycle analyzer self-test passed"
