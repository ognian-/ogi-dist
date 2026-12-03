#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_revision.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-revision-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

raw=$temporary_dir/raw.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv

printf '%s\n' \
  'pair	position	sample	schema	workload	variant	operations	elapsed_ns	requested_bytes	returned_bytes	committed_bytes	live_bytes	peak_owned_bytes	peak_committed_bytes	copied_bytes	copy_move_constructors	saved_pointer_failures	metadata_bytes	bookkeeping_bytes	largest_free_bytes	late_large_success	visited_units	splits	coalesces	expansion_attempts	expansion_successes	allocation_calls	full_recovery	checksum' \
  > "$raw"

workloads='raw_order chain_trace mixed_fragmentation growth_corridor segmented_append planned_segmented_append awkward_capacity'
variants='page_direct page_control chain_allocator cdra_pack cdra_growth cdra_declared cdra_declared_scoped'
for sample in 1 2 3; do
  for workload in $workloads; do
    for variant in $variants; do
      elapsed=1000
      returned=100
      committed=100
      metadata=10
      bookkeeping=300
      largest=1000
      visited=40
      copied=0
      pointer_failures=0
      case "$variant" in
        page_direct) elapsed=1000 ;;
        page_control) elapsed=1000; bookkeeping=400 ;;
        chain_allocator) metadata=1000; elapsed=3000 ;;
        cdra_pack) metadata=100; elapsed=900; bookkeeping=200 ;;
        cdra_growth)
          metadata=100; elapsed=1200; bookkeeping=200; visited=100;
          largest=500
          ;;
        cdra_declared)
          metadata=100; elapsed=850; bookkeeping=200; visited=20
          ;;
        cdra_declared_scoped)
          metadata=100; elapsed=850; bookkeeping=240; visited=1
          ;;
      esac
      if [ "$workload" = segmented_append ]; then
        case "$variant" in cdra_*) returned=200; committed=200 ;; esac
      fi
      if { [ "$workload" = mixed_fragmentation ] ||
           [ "$workload" = growth_corridor ]; } &&
         { [ "$variant" = page_direct ] ||
           [ "$variant" = chain_allocator ]; }; then
        copied=100
        pointer_failures=1
      fi
      printf '%s	AB	%s	cdra-v2	%s	%s	10	%s	100	%s	%s	0	100	%s	%s	0	%s	%s	%s	%s	1	%s	1	1	1	1	10	1	7\n' \
        "$sample" "$sample" "$workload" "$variant" "$elapsed" \
        "$returned" "$committed" "$committed" "$copied" \
        "$pointer_failures" "$metadata" "$bookkeeping" "$largest" \
        "$visited" >> "$raw"
    done
    if [ "$workload" = raw_order ] || [ "$workload" = chain_trace ] ||
       [ "$workload" = mixed_fragmentation ] ||
       [ "$workload" = awkward_capacity ]; then
      printf '%s	AB	%s	cdra-v2	%s	page_scatter	10	1100	100	100	100	0	100	100	0	0	0	10	300	1000	1	10	1	1	1	1	10	1	7\n' \
        "$sample" "$sample" "$workload" >> "$raw"
    fi
    if [ "$workload" = segmented_append ] ||
       [ "$workload" = planned_segmented_append ]; then
      printf '%s	AB	%s	cdra-v2	%s	chain_int	10	4000	100	100	100	0	100	100	0	0	0	1000	300	1000	1	0	0	0	0	0	4	1	7\n' \
        "$sample" "$sample" "$workload" >> "$raw"
    fi
  done
done

"$analyzer" "$raw" "$summary" "$comparisons" "$assessment"

awk -F '\t' '
  NR == 1 { next }
  { rows++ }
  $30 != "pass" { bad = 1 }
  END { exit !(rows == 55 && !bad) }
' "$summary"

awk -F '\t' '
  $1 == "metadata_ratio" && $4 == "pass" { metadata = 1 }
  $1 == "declared_pointer_stability" && $4 == "pass" { pointers = 1 }
  $1 == "growth_search_and_locality" && $4 == "pass" { search = 1 }
  $1 == "planned_segment_tail" && $4 == "pass" { planning = 1 }
  $1 == "compensating_advantage" && $4 == "pass" { advantage = 1 }
  $1 == "preliminary_decision" && $2 == "continue" { decision = 1 }
  END { exit !(metadata && pointers && search && planning && advantage && decision) }
' "$assessment"

awk -F '\t' '
  NR > 1 { rows++ }
  END { exit !(rows == 108) }
' "$comparisons"

malformed=$temporary_dir/malformed.tsv
printf 'wrong\theader\n' > "$malformed"
if "$analyzer" "$malformed" "$temporary_dir/a" "$temporary_dir/b" \
    "$temporary_dir/c" >/dev/null 2>&1; then
  echo "malformed analyzer input unexpectedly succeeded" >&2
  exit 1
fi

echo "PASS: CDRA revision analyzer schema, gates, and rejection"
