#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$repo_root/common/bench/analyze_cdra_caller_compiled.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-compiled-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

header='comparison\tpair\tposition\tside\tschema\tworkload\tscale\tvariant\toperations\telapsed_ns\tleaf_count\tsegment_count\tcompile_calls\treplay_calls\tdynamic_calls\treject_calls\tplan_attempts\tenvelope_visited_nodes\tfallback_visited_nodes\tclaim_preflight_nodes\tclaim_commit_nodes\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tprogram_bytes\tlease_bytes\tallocator_bytes\tbuilder_bytes\toperation_constructors\toperation_copy_moves\toperation_destructors\tstable_address_failures\tlive_value_failures\trejection_mutations\tfull_recovery\tchecksum\ttimer_boundaries'

emit_row() {
  comparison=$1
  pair=$2
  side=$3
  scale=$4
  topology=$5
  variant=$6
  elapsed=$7
  position=BA
  if [ $((pair % 2)) -eq 1 ]; then position=AB; fi
  leaves=1025
  if [ "$scale" = cache ]; then leaves=129; fi
  segments=2
  compile_calls=0
  replay_calls=0
  dynamic_calls=0
  reject_calls=0
  plans=0
  envelope=0
  preflight=0
  commit=0
  ownership=40
  release_parent=60
  program_bytes=0
  lease_bytes=168
  allocator_bytes=224
  builder_bytes=216
  constructors=0
  destructors=0
  workload=lifecycle
  case "$variant" in
    compiled_*|builder_compiled_*|reject_compiled_*)
      replay_calls=10; program_bytes=96; preflight=10; commit=20 ;;
    first_*)
      replay_calls=10; compile_calls=10; program_bytes=96
      preflight=10; commit=20 ;;
    dynamic_*)
      dynamic_calls=10; plans=10; envelope=100; preflight=40; commit=40 ;;
    exact_*)
      dynamic_calls=10; preflight=40; commit=40 ;;
    region_*)
      dynamic_calls=10; preflight=20; commit=20; lease_bytes=0 ;;
    builder_dynamic_*)
      dynamic_calls=10; plans=10; envelope=100; preflight=40; commit=40 ;;
    reject_dynamic_*)
      dynamic_calls=10; plans=10; envelope=100; lease_bytes=0 ;;
    chain_*)
      dynamic_calls=10; segments=1; ownership=0; release_parent=0
      allocator_bytes=512; lease_bytes=0 ;;
  esac
  case "$variant" in
    builder_*) workload=builder; constructors=170; destructors=170; lease_bytes=344 ;;
    reject_*) workload=reject; reject_calls=10; ownership=0; release_parent=0; lease_bytes=0 ;;
    first_*) workload=first ;;
    region_*) workload=region ;;
    chain_*) workload=chain ;;
  esac
  printf '%s\t%s\t%s\t%s\tcdra-caller-compiled-v1\t%s\t%s\t%s' \
    "$comparison" "$pair" "$position" "$side" "$workload" "$scale" "$variant"
  printf '\t10\t%s\t%s\t%s\t%s\t%s\t%s\t%s' \
    "$elapsed" "$leaves" "$segments" "$compile_calls" "$replay_calls" \
    "$dynamic_calls" "$reject_calls"
  printf '\t%s\t%s\t0\t%s\t%s\t%s\t%s\t20\t20' \
    "$plans" "$envelope" "$preflight" "$commit" "$ownership" "$release_parent"
  printf '\t%s\t%s\t%s\t%s\t%s\t0\t%s\t0\t0\t0\t1\t77\t2\n' \
    "$program_bytes" "$lease_bytes" "$allocator_bytes" "$builder_bytes" \
    "$constructors" "$destructors"
}

candidate_variant() {
  case "$1" in
    hot_compiled_dynamic|exact_compiled_exact|context_chain) echo compiled_$2 ;;
    first_compiled_dynamic) echo first_$2 ;;
    builder_compiled_dynamic) echo builder_compiled_$2 ;;
    reject_compiled_dynamic) echo reject_compiled_$2 ;;
    isolation_dynamic) echo dynamic_$2 ;;
    isolation_exact) echo exact_$2 ;;
    isolation_builder) echo builder_dynamic_$2 ;;
    isolation_region) echo region_$2 ;;
  esac
}

baseline_variant() {
  case "$1" in
    hot_compiled_dynamic|first_compiled_dynamic|isolation_dynamic) echo dynamic_$2 ;;
    exact_compiled_exact|isolation_exact) echo exact_$2 ;;
    builder_compiled_dynamic|isolation_builder) echo builder_dynamic_$2 ;;
    reject_compiled_dynamic) echo reject_dynamic_$2 ;;
    isolation_region) echo region_$2 ;;
    context_chain) echo chain_$2 ;;
  esac
}

elapsed_for() {
  case "$1:$2" in
    hot_compiled_dynamic:A|exact_compiled_exact:A) echo 500 ;;
    hot_compiled_dynamic:B|exact_compiled_exact:B) echo 1000 ;;
    first_compiled_dynamic:*) echo 1000 ;;
    builder_compiled_dynamic:A) echo 1000 ;;
    builder_compiled_dynamic:B) echo 2000 ;;
    reject_compiled_dynamic:A) echo 1000 ;;
    reject_compiled_dynamic:B) echo 900 ;;
    isolation_*:*) echo 1000 ;;
    context_chain:A) echo 1000 ;;
    context_chain:B) echo 2000 ;;
  esac
}

write_matrix() {
  output=$1
  printf '%b\n' "$header" > "$output"
  for comparison in hot_compiled_dynamic exact_compiled_exact first_compiled_dynamic builder_compiled_dynamic reject_compiled_dynamic isolation_dynamic isolation_exact isolation_builder isolation_region context_chain; do
    for scale in cache standard; do
      for topology in packed frontier; do
        emit_row "$comparison" 1 A "$scale" "$topology" \
          "$(candidate_variant "$comparison" "$topology")" \
          "$(elapsed_for "$comparison" A)" >> "$output"
        emit_row "$comparison" 1 B "$scale" "$topology" \
          "$(baseline_variant "$comparison" "$topology")" \
          "$(elapsed_for "$comparison" B)" >> "$output"
      done
    done
  done
}

analyze() {
  raw=$1
  stem=$2
  CDRA_COMPILED_TEST_SAMPLES=1 "$analyzer" "$raw" \
    "$temporary_dir/$stem-summary.tsv" "$temporary_dir/$stem-comparisons.tsv" \
    "$temporary_dir/$stem-assessment.tsv"
}

expect_reject() {
  raw=$1
  stem=$2
  if analyze "$raw" "$stem" >/dev/null 2>&1; then
    echo "analyzer accepted invalid fixture: $stem" >&2
    exit 1
  fi
}

valid=$temporary_dir/valid.tsv
write_matrix "$valid"
analyze "$valid" valid
if ! awk -F '\t' '$1 == "campaign" && $2 == "eligible" { ok = 1 } END { exit ok ? 0 : 1 }' \
  "$temporary_dir/valid-assessment.tsv"; then
  echo "valid synthetic campaign was not eligible" >&2
  exit 1
fi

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
  'address:33:1' \
  'value:34:1' \
  'rejection:35:1' \
  'recovery:36:0' \
  'layout:28:225' \
  'copy:31:1' \
  'lifetime:32:1' \
  'work:17:1'; do
  name=${specification%%:*}
  rest=${specification#*:}
  field=${rest%%:*}
  value=${rest#*:}
  mutated=$temporary_dir/$name.tsv
  awk -F '\t' -v OFS='\t' -v field="$field" -v value="$value" \
    'NR == 2 { $field = value } { print }' "$valid" > "$mutated"
  expect_reject "$mutated" "$name"
done

# Each timing threshold is fail-closed while structurally valid evidence still
# exits successfully so a stopped experiment can retain its artifacts.
for specification in \
  'hot_compiled_dynamic:900' \
  'exact_compiled_exact:900' \
  'first_compiled_dynamic:1300' \
  'builder_compiled_dynamic:1800' \
  'reject_compiled_dynamic:1300' \
  'isolation_dynamic:1200' \
  'isolation_exact:1200' \
  'isolation_builder:1200' \
  'isolation_region:1200'; do
  name=${specification%%:*}
  elapsed=${specification#*:}
  mutated=$temporary_dir/timing-$name.tsv
  awk -F '\t' -v OFS='\t' -v name="$name" -v elapsed="$elapsed" \
    '$1 == name && $4 == "A" { $10 = elapsed } { print }' "$valid" > "$mutated"
  analyze "$mutated" "timing-$name"
  awk -F '\t' '$1 == "campaign" && $2 == "stop" { ok = 1 } END { exit ok ? 0 : 1 }' \
    "$temporary_dir/timing-$name-assessment.tsv"
done

# Three stable invariants with deliberately dispersed time prove the decisive
# noise gate. Only one comparison is needed in analyzer test mode.
noisy=$temporary_dir/noisy.tsv
printf '%b\n' "$header" > "$noisy"
for pair in 1 2 3; do
  case "$pair" in 1) a=400; b=1000 ;; 2) a=600; b=1000 ;; *) a=800; b=1000 ;; esac
  emit_row hot_compiled_dynamic "$pair" A cache packed compiled_packed "$a" >> "$noisy"
  emit_row hot_compiled_dynamic "$pair" B cache packed dynamic_packed "$b" >> "$noisy"
done
CDRA_COMPILED_TEST_SAMPLES=3 CDRA_COMPILED_TEST_MATRIX=0 "$analyzer" "$noisy" \
  "$temporary_dir/noisy-summary.tsv" "$temporary_dir/noisy-comparisons.tsv" \
  "$temporary_dir/noisy-assessment.tsv"
awk -F '\t' '$1 == "campaign" && $2 == "stop" { ok = 1 } END { exit ok ? 0 : 1 }' \
  "$temporary_dir/noisy-assessment.tsv"

echo "CDRA caller-compiled analyzer self-test passed"
