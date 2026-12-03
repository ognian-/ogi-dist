#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_topology.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-topology-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv

printf '%b\n' \
  'pair\tposition\tsample\tschema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_provisioned_bytes\tsegments_returned\telements_constructed\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tplan_attempts\tenvelope_visited_nodes\tfallback_visited_nodes\tclaim_preflight_nodes\tclaim_commit_nodes\trelease_parent_nodes\townership_validation_nodes\tfrontier_queries\tfrontier_order_reads\tfrontier_skipped_orders\tfrontier_capacity_rejections\tobservation_units\tfull_validation_state_reads\tsplit_operations\tcoalesce_operations\tlargest_free_bytes\tlate_large_success\tfull_recovery\trejection_observed\tchecksum' \
  > "$raw"

emit_row() {
  sample=$1
  workload=$2
  variant=$3
  operations=100
  elapsed=1000
  requested=0
  allocator_requested=0
  returned=0
  committed=0
  peak=0
  metadata=100000
  frontier=0
  bookkeeping=224
  directory_used=0
  directory_capacity=0
  directory_provisioned=0
  segments=0
  elements=0
  destructors=0
  allocations=0
  releases=0
  plans=0
  envelope=0
  fallback=0
  claim_preflight=0
  claim_commit=0
  release_parent=0
  ownership=0
  frontier_queries=0
  frontier_reads=0
  frontier_skips=0
  frontier_rejections=0
  observation=0
  validation=0
  splits=0
  coalesces=0
  largest=4294967296
  rejection=0
  checksum=7

  case "$variant" in
    frontier)
      elapsed=1050
      frontier=168
      ;;
    page)
      elapsed=1100
      metadata=30000
      bookkeeping=128
      ;;
  esac

  case "$workload" in
    cold_initialize) ;;
    available_preflight)
      requested=60000
      allocator_requested=60000
      plans=100
      envelope=100
      if [ "$variant" = frontier ]; then frontier_reads=100; fi
      ;;
    exhausted_preflight)
      requested=65000
      allocator_requested=65000
      plans=100
      rejection=100
      largest=4096
      if [ "$variant" = packed ]; then
        envelope=100
        fallback=1000
      else
        elapsed=100
        frontier_reads=2100
        frontier_rejections=100
      fi
      ;;
    exact_cycle)
      requested=50000
      allocator_requested=50000
      returned=50000
      committed=50000
      peak=500
      allocations=100
      releases=100
      claim_preflight=1000
      claim_commit=1000
      release_parent=1000
      splits=900
      coalesces=900
      ;;
    composite_cycle)
      requested=60000
      allocator_requested=60000
      returned=60000
      committed=60000
      peak=600
      directory_used=3
      directory_capacity=4
      directory_provisioned=64
      segments=300
      allocations=100
      releases=100
      plans=100
      envelope=100
      claim_preflight=3000
      claim_commit=3000
      release_parent=3000
      if [ "$variant" = frontier ]; then frontier_reads=100; fi
      if [ "$variant" = page ]; then
        directory_used=1
        directory_provisioned=32
        segments=100
        plans=0
        envelope=0
        claim_preflight=0
        claim_commit=0
        release_parent=0
      fi
      ;;
    fragmented_cycle)
      requested=50000
      allocator_requested=50000
      returned=50000
      committed=50000
      peak=500
      directory_used=5
      directory_capacity=8
      directory_provisioned=128
      segments=500
      allocations=100
      releases=100
      plans=200
      largest=4096
      if [ "$variant" = packed ]; then
        envelope=1000
        fallback=1000
      elif [ "$variant" = frontier ]; then
        elapsed=800
        fallback=1000
        frontier_reads=2000
      else
        plans=0
        fallback=0
      fi
      ;;
    largest_query)
      observation=100000
      if [ "$variant" = frontier ]; then
        elapsed=10
        frontier_queries=100
        frontier_reads=2100
        observation=2100
      elif [ "$variant" = page ]; then
        observation=50000
        largest=$((largest - sample * 4096))
        checksum=$((checksum + sample))
      fi
      ;;
    full_validation)
      validation=100000
      observation=100000
      ;;
    builder_lifecycle|builder_cursor|raw_lifecycle|raw_cursor)
      requested=60000
      allocator_requested=60000
      returned=60000
      committed=60000
      peak=600
      directory_used=3
      directory_capacity=4
      directory_provisioned=64
      segments=300
      elements=100
      destructors=100
      allocations=100
      releases=100
      plans=200
      envelope=200
      claim_preflight=3000
      claim_commit=3000
      release_parent=3000
      if [ "$variant" = frontier ]; then frontier_reads=200; fi
      if [ "$variant" = page ]; then
        directory_used=1
        directory_provisioned=32
        segments=100
        plans=0
        envelope=0
        claim_preflight=0
        claim_commit=0
        release_parent=0
      fi
      ;;
  esac

  printf '%b\n' \
    "$sample\tAB\t$sample\tcdra-topology-v1\t$workload\t$variant\t$operations\t$elapsed\t$requested\t$allocator_requested\t$returned\t$committed\t0\t$peak\t$metadata\t$frontier\t$bookkeeping\t$directory_used\t$directory_capacity\t$directory_provisioned\t$segments\t$elements\t0\t$destructors\t0\t$allocations\t$releases\t$plans\t$envelope\t$fallback\t$claim_preflight\t$claim_commit\t$release_parent\t$ownership\t$frontier_queries\t$frontier_reads\t$frontier_skips\t$frontier_rejections\t$observation\t$validation\t$splits\t$coalesces\t$largest\t1\t1\t$rejection\t$checksum" \
    >> "$raw"
}

applicable() {
  case "$1:$2" in
    available_preflight:page|exhausted_preflight:page|full_validation:page) return 1 ;;
    *) return 0 ;;
  esac
}

workloads='cold_initialize available_preflight exhausted_preflight exact_cycle composite_cycle fragmented_cycle largest_query full_validation builder_lifecycle builder_cursor raw_lifecycle raw_cursor'
variants='packed frontier page'
for sample in 1 2 3; do
  for workload in $workloads; do
    for variant in $variants; do
      if applicable "$workload" "$variant"; then
        emit_row "$sample" "$workload" "$variant"
      fi
    done
  done
done

"$analyzer" "$raw" "$summary" "$comparisons" "$assessment"

awk -F '\t' '
  NR == 1 { next }
  { rows++ }
  $NF != "pass" { bad = 1 }
  END { exit !(rows == 33 && !bad) }
' "$summary"

awk -F '\t' '
  $1 == "frontier_storage_ratio" && $4 == "pass" { storage = 1 }
  $1 == "deterministic_equivalence" && $4 == "pass" { same = 1 }
  $1 == "exhausted_preflight_reduction" && $4 == "pass" { exhausted = 1 }
  $1 == "largest_query_reduction" && $4 == "pass" { query = 1 }
  $1 == "fragmented_placement" && $4 == "pass" { fragmented = 1 }
  $1 == "summary_application_regressions" && $2 == 0 && $4 == "pass" { app = 1 }
  $1 == "preliminary_frontier_decision" && $2 == "continue" { decision = 1 }
  END { exit !(storage && same && exhausted && query && fragmented && app && decision) }
' "$assessment"

awk -F '\t' 'NR > 1 { rows++ } END { exit !(rows == 30) }' "$comparisons"

unstable=$temporary_dir/unstable.tsv
awk -F '\t' -v OFS='\t' '
  NR == 1 { print; next }
  $3 == 2 && $5 == "exact_cycle" && $6 == "frontier" { ++$47 }
  { print }
' "$raw" > "$unstable"
"$analyzer" "$unstable" "$temporary_dir/unstable-summary" \
  "$temporary_dir/unstable-comparisons" "$temporary_dir/unstable-assessment"
awk -F '\t' '
  $1 == "exact_cycle" && $2 == "frontier" && $NF == "fail" { row = 1 }
  END { exit !row }
' "$temporary_dir/unstable-summary"

regressed=$temporary_dir/regressed.tsv
awk -F '\t' -v OFS='\t' '
  NR == 1 { print; next }
  $5 == "builder_lifecycle" && $6 == "frontier" { $8 = 1300 }
  { print }
' "$raw" > "$regressed"
"$analyzer" "$regressed" "$temporary_dir/regressed-summary" \
  "$temporary_dir/regressed-comparisons" "$temporary_dir/regressed-assessment"
awk -F '\t' '
  $1 == "summary_application_regressions" && $4 == "fail" { timing = 1 }
  $1 == "preliminary_frontier_decision" && $2 == "revise" { decision = 1 }
  END { exit !(timing && decision) }
' "$temporary_dir/regressed-assessment"

broken=$temporary_dir/broken.tsv
awk -F '\t' -v OFS='\t' '
  NR == 1 { print; next }
  $5 == "largest_query" && $6 == "frontier" { $8 = 200000 }
  { print }
' "$raw" > "$broken"
"$analyzer" "$broken" "$temporary_dir/broken-summary" \
  "$temporary_dir/broken-comparisons" "$temporary_dir/broken-assessment"
awk -F '\t' '
  $1 == "largest_query_reduction" && $4 == "fail" { query = 1 }
  $1 == "preliminary_frontier_decision" && $2 == "stop" { decision = 1 }
  END { exit !(query && decision) }
' "$temporary_dir/broken-assessment"

malformed=$temporary_dir/malformed.tsv
printf 'wrong\theader\n' > "$malformed"
if "$analyzer" "$malformed" "$temporary_dir/a" "$temporary_dir/b" \
    "$temporary_dir/c" >/dev/null 2>&1; then
  echo "malformed topology analyzer input unexpectedly succeeded" >&2
  exit 1
fi

echo "PASS: CDRA topology analyzer schema, gates, decisions, and rejection"
