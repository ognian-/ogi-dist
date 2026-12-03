#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv

printf '%s\n' \
  'pair	position	sample	schema	workload	variant	operations	elapsed_ns	requested_bytes	returned_bytes	live_bytes	peak_owned_bytes	copied_bytes	copy_move_constructors	saved_pointer_failures	metadata_bytes	bookkeeping_bytes	largest_free_bytes	late_large_success	visited_units	splits	coalesces	expansion_attempts	expansion_successes	allocation_calls	full_recovery	checksum' \
  > "$raw"

workloads='raw_order chain_trace mixed_fragmentation growth_corridor segmented_append awkward_capacity'
variants='page_direct page_control chain_allocator cdra_pack cdra_growth'
for sample in 1 2 3; do
  for workload in $workloads; do
    for variant in $variants; do
      elapsed=1000
      metadata=10
      copied=0
      pointer_failures=0
      case "$variant" in
        chain_allocator) metadata=1000; elapsed=3000 ;;
        cdra_pack) metadata=100; elapsed=900 ;;
        cdra_growth) metadata=100; elapsed=800 ;;
      esac
      if [ "$workload" = mixed_fragmentation ]; then
        case "$variant" in
          page_direct|page_control|chain_allocator)
            copied=4096
            pointer_failures=1
            ;;
        esac
      fi
      printf '%s\tAB\t%s\tcdra-v1\t%s\t%s\t10\t%s\t100\t100\t0\t100\t%s\t0\t%s\t%s\t32\t1000\t1\t10\t1\t1\t1\t1\t10\t1\t7\n' \
        "$sample" "$sample" "$workload" "$variant" "$elapsed" "$copied" \
        "$pointer_failures" "$metadata" >> "$raw"
    done
    if [ "$workload" = raw_order ] || [ "$workload" = chain_trace ] ||
       [ "$workload" = mixed_fragmentation ] ||
       [ "$workload" = awkward_capacity ]; then
      copied=0
      pointer_failures=0
      if [ "$workload" = mixed_fragmentation ]; then
        copied=4096
        pointer_failures=1
      fi
      printf '%s\tAB\t%s\tcdra-v1\t%s\tpage_scatter\t10\t1100\t100\t100\t0\t100\t%s\t0\t%s\t10\t32\t1000\t1\t10\t1\t1\t1\t1\t10\t1\t7\n' \
        "$sample" "$sample" "$workload" "$copied" "$pointer_failures" >> "$raw"
    fi
    if [ "$workload" = segmented_append ]; then
      printf '%s\tAB\t%s\tcdra-v1\t%s\tchain_int\t10\t4000\t100\t100\t0\t100\t0\t0\t0\t1000\t32\t1000\t1\t0\t0\t0\t0\t0\t4\t1\t7\n' \
        "$sample" "$sample" "$workload" >> "$raw"
    fi
  done
done

"$analyzer" "$raw" "$summary" "$comparisons" "$assessment"

awk -F '\t' '
  NR == 1 { next }
  { rows++ }
  $27 != "pass" { bad = 1 }
  END { exit !(rows == 35 && !bad) }
' "$summary"

awk -F '\t' '
  $1 == "metadata_ratio" && $4 == "pass" { metadata = 1 }
  $1 == "topology_copy_advantage" && $4 == "pass" { advantage = 1 }
  $1 == "preliminary_decision" && $2 == "continue" { decision = 1 }
  END { exit !(metadata && advantage && decision) }
' "$assessment"

awk -F '\t' '
  NR > 1 { rows++ }
  END { exit !(rows == 46) }
' "$comparisons"

malformed=$temporary_dir/malformed.tsv
printf 'wrong\theader\n' > "$malformed"
if "$analyzer" "$malformed" "$temporary_dir/a" "$temporary_dir/b" \
    "$temporary_dir/c" >/dev/null 2>&1; then
  echo "malformed analyzer input unexpectedly succeeded" >&2
  exit 1
fi

echo "PASS: CDRA benchmark analyzer schema, thresholds, and rejection"
