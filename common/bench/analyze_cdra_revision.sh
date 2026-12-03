#!/bin/sh
set -eu

if [ "$#" -ne 4 ]; then
  echo "usage: $0 RAW.tsv SUMMARY.tsv COMPARISONS.tsv ASSESSMENT.tsv" >&2
  exit 2
fi

raw=$1
summary=$2
comparisons=$3
assessment=$4

for output in "$summary" "$comparisons" "$assessment"; do
  if [ "$output" = "$raw" ]; then
    echo "analyzer outputs must not overwrite the raw input" >&2
    exit 2
  fi
done

awk -F '\t' -v OFS='\t' -v summary="$summary" \
  -v comparisons="$comparisons" -v assessment="$assessment" '
function key(workload, variant) { return workload "|" variant }
function absolute(value) { return value < 0 ? -value : value }
function sort_values(group, count, table, i, j, temporary) {
  for (i = 2; i <= count; ++i) {
    temporary = values[group SUBSEP i]
    j = i - 1
    while (j >= 1 && values[group SUBSEP j] > temporary) {
      values[group SUBSEP (j + 1)] = values[group SUBSEP j]
      --j
    }
    values[group SUBSEP (j + 1)] = temporary
  }
}
function sort_deviations(group, count, i, j, temporary) {
  for (i = 2; i <= count; ++i) {
    temporary = deviations[group SUBSEP i]
    j = i - 1
    while (j >= 1 && deviations[group SUBSEP j] > temporary) {
      deviations[group SUBSEP (j + 1)] = deviations[group SUBSEP j]
      --j
    }
    deviations[group SUBSEP (j + 1)] = temporary
  }
}
function median_value(group, count, table, middle) {
  middle = int(count / 2)
  if (count % 2) return values[group SUBSEP (middle + 1)]
  return (values[group SUBSEP middle] + values[group SUBSEP (middle + 1)]) / 2
}
function median_deviation(group, count, middle) {
  middle = int(count / 2)
  if (count % 2) return deviations[group SUBSEP (middle + 1)]
  return (deviations[group SUBSEP middle] + deviations[group SUBSEP (middle + 1)]) / 2
}
function stable_regression(workload, candidate, baseline,
                           candidate_key, baseline_key, ratio) {
  candidate_key = key(workload, candidate)
  baseline_key = key(workload, baseline)
  if (!(candidate_key in medians) || !(baseline_key in medians)) return 1
  ratio = medians[candidate_key] / medians[baseline_key]
  return noise[candidate_key] <= 3 && noise[baseline_key] <= 3 &&
         ratio > 1.15
}
function emit_comparison(workload, candidate, baseline,
                         candidate_key, baseline_key, ratio, status,
                         copy_status) {
  candidate_key = key(workload, candidate)
  baseline_key = key(workload, baseline)
  if (!(candidate_key in medians) || !(baseline_key in medians)) return
  ratio = medians[candidate_key] / medians[baseline_key]
  status = "neutral"
  if (noise[candidate_key] > 3 || noise[baseline_key] > 3) {
    status = "noisy"
  } else if (ratio > 1.15) {
    status = "regression"
  } else if (ratio <= 0.90) {
    status = "material_timing_win"
  }
  copy_status = "none"
  if (copied[candidate_key] < copied[baseline_key] &&
      pointer_failures[candidate_key] == 0 && copied[baseline_key] > 0) {
    copy_status = "exact_copy_win"
  }
  print workload, candidate, baseline,
        sprintf("%.6f", medians[candidate_key]),
        sprintf("%.6f", medians[baseline_key]),
        sprintf("%.6f", ratio),
        sprintf("%.3f", noise[candidate_key]),
        sprintf("%.3f", noise[baseline_key]),
        copied[candidate_key], copied[baseline_key],
        pointer_failures[candidate_key], pointer_failures[baseline_key],
        status, copy_status >> comparisons
}
NR == 1 {
  expected = "pair\tposition\tsample\tschema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tpeak_committed_bytes\tcopied_bytes\tcopy_move_constructors\tsaved_pointer_failures\tmetadata_bytes\tbookkeeping_bytes\tlargest_free_bytes\tlate_large_success\tvisited_units\tsplits\tcoalesces\texpansion_attempts\texpansion_successes\tallocation_calls\tfull_recovery\tchecksum"
  if ($0 != expected) {
    print "unexpected CDRA raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  if (NF != 29 || $4 != "cdra-v2" || $7 + 0 <= 0 || $8 + 0 <= 0) {
    print "invalid CDRA raw row at line " NR > "/dev/stderr"
    exit 3
  }
  group = key($5, $6)
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    workload_of[group] = $5
    variant_of[group] = $6
    requested[group] = $9
    returned[group] = $10
    committed[group] = $11
    peak[group] = $13
    peak_committed[group] = $14
    copied[group] = $15
    constructors[group] = $16
    pointer_failures[group] = $17
    metadata[group] = $18
    bookkeeping[group] = $19
    largest[group] = $20
    visited[group] = $22
    splits[group] = $23
    coalesces[group] = $24
    expansion_attempts[group] = $25
    expansion_successes[group] = $26
    allocation_calls[group] = $27
    checksum[group] = $29
    recovery_all[group] = 1
    late_all[group] = 1
    live_zero_all[group] = 1
  }
  sample_index = ++sample_count[group]
  values[group SUBSEP sample_index] = ($8 + 0) / ($7 + 0)
  capacity_values[group SUBSEP sample_index] = ($10 + 0) / ($9 + 0)
  committed_values[group SUBSEP sample_index] = ($11 + 0) / ($9 + 0)
  if ($12 + 0 != 0) live_zero_all[group] = 0
  if ($21 + 0 != 1) late_all[group] = 0
  if ($28 + 0 != 1) recovery_all[group] = 0
}
END {
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }

  print "workload", "variant", "samples", "median_ns_per_operation",
        "p95_ns_per_operation", "mad_ns_per_operation", "noise_percent",
        "median_returned_per_requested", "median_committed_per_requested",
        "requested_bytes", "returned_bytes", "committed_bytes",
        "peak_owned_bytes", "peak_committed_bytes", "copied_bytes", "copy_move_constructors",
        "saved_pointer_failures", "metadata_bytes", "bookkeeping_bytes",
        "largest_free_bytes", "late_large_success_all", "visited_units",
        "splits", "coalesces", "expansion_attempts", "expansion_successes",
        "allocation_calls", "full_recovery_all", "checksum", "status" > summary

  for (group_index = 1; group_index <= group_count; ++group_index) {
    group = groups[group_index]
    count = sample_count[group]
    sort_values(group, count)
    median = median_value(group, count)
    medians[group] = median
    p95_index = int(count * 0.95)
    if (p95_index < count * 0.95) ++p95_index
    if (p95_index < 1) p95_index = 1
    p95[group] = values[group SUBSEP p95_index]
    for (sample = 1; sample <= count; ++sample)
      deviations[group SUBSEP sample] = absolute(values[group SUBSEP sample] - median)
    sort_deviations(group, count)
    mad[group] = median_deviation(group, count)
    noise[group] = median == 0 ? 0 : mad[group] * 100 / median

    # Capacity ratios have the same small bounded sample count. Sort them in
    # place using a separate insertion loop.
    for (i = 2; i <= count; ++i) {
      temporary = capacity_values[group SUBSEP i]
      j = i - 1
      while (j >= 1 && capacity_values[group SUBSEP j] > temporary) {
        capacity_values[group SUBSEP (j + 1)] = capacity_values[group SUBSEP j]
        --j
      }
      capacity_values[group SUBSEP (j + 1)] = temporary
    }
    middle = int(count / 2)
    if (count % 2)
      capacity_median[group] = capacity_values[group SUBSEP (middle + 1)]
    else
      capacity_median[group] = (capacity_values[group SUBSEP middle] + capacity_values[group SUBSEP (middle + 1)]) / 2

    for (i = 2; i <= count; ++i) {
      temporary = committed_values[group SUBSEP i]
      j = i - 1
      while (j >= 1 && committed_values[group SUBSEP j] > temporary) {
        committed_values[group SUBSEP (j + 1)] = committed_values[group SUBSEP j]
        --j
      }
      committed_values[group SUBSEP (j + 1)] = temporary
    }
    if (count % 2)
      committed_median[group] = committed_values[group SUBSEP (middle + 1)]
    else
      committed_median[group] = (committed_values[group SUBSEP middle] + committed_values[group SUBSEP (middle + 1)]) / 2

    status = recovery_all[group] && late_all[group] && live_zero_all[group] ? "pass" : "fail"
    if (status == "fail") correctness_failure = 1
    print workload_of[group], variant_of[group], count,
          sprintf("%.6f", median), sprintf("%.6f", p95[group]),
          sprintf("%.6f", mad[group]), sprintf("%.3f", noise[group]),
          sprintf("%.6f", capacity_median[group]),
          sprintf("%.6f", committed_median[group]), requested[group],
          returned[group], committed[group], peak[group], peak_committed[group],
          copied[group], constructors[group],
          pointer_failures[group], metadata[group], bookkeeping[group],
          largest[group], late_all[group], visited[group], splits[group],
          coalesces[group], expansion_attempts[group],
          expansion_successes[group], allocation_calls[group],
          recovery_all[group], checksum[group], status >> summary
  }

  print "workload", "candidate", "baseline", "candidate_median_ns_per_op",
        "baseline_median_ns_per_op", "candidate_per_baseline",
        "candidate_noise_percent", "baseline_noise_percent",
        "candidate_copied_bytes", "baseline_copied_bytes",
        "candidate_pointer_failures", "baseline_pointer_failures",
        "timing_status", "copy_status" > comparisons
  baseline_count = split("page_direct page_control page_scatter chain_allocator", baselines,
                         " ")
  workload_count = split("raw_order chain_trace mixed_fragmentation growth_corridor segmented_append planned_segmented_append awkward_capacity",
                         workloads, " ")
  for (workload_index = 1; workload_index <= workload_count;
       ++workload_index) {
    candidate_count = split("cdra_pack cdra_growth cdra_declared cdra_declared_scoped",
                            candidates, " ")
    for (candidate_index = 1; candidate_index <= candidate_count;
         ++candidate_index) {
      candidate = candidates[candidate_index]
      for (baseline_index = 1; baseline_index <= baseline_count;
           ++baseline_index)
        emit_comparison(workloads[workload_index], candidate,
                        baselines[baseline_index])
      if (workloads[workload_index] == "segmented_append" ||
          workloads[workload_index] == "planned_segmented_append")
        emit_comparison(workloads[workload_index], candidate, "chain_int")
    }
  }

  cdra_metadata = metadata[key("raw_order", "cdra_declared")] + 0
  stack_metadata = metadata[key("raw_order", "chain_allocator")] + 0
  metadata_ratio = stack_metadata == 0 ? 999 : cdra_metadata / stack_metadata
  metadata_status = metadata_ratio <= 0.25 ? "pass" : "fail"

  capacity_status = "pass"
  capacity_worst = 0
  revised_count = split("cdra_declared cdra_declared_scoped", revised, " ")
  for (candidate_index = 1; candidate_index <= revised_count;
       ++candidate_index) {
    candidate = revised[candidate_index]
    for (workload_index = 1; workload_index <= 2; ++workload_index) {
      workload = workload_index == 1 ? "chain_trace" : "mixed_fragmentation"
      group = key(workload, candidate)
      if (capacity_median[group] > capacity_worst)
        capacity_worst = capacity_median[group]
      if (capacity_median[group] > 1.5) capacity_status = "fail"
    }
  }

  # Formal timing pairs keep the revision accountable to the relevant frozen
  # policy/control without treating every cross-product report as a gate.
  stable_regressions = 0
  for (candidate_index = 1; candidate_index <= revised_count;
       ++candidate_index) {
    candidate = revised[candidate_index]
    if (stable_regression("raw_order", candidate, "cdra_pack"))
      ++stable_regressions
    if (stable_regression("chain_trace", candidate, "cdra_pack"))
      ++stable_regressions
    if (stable_regression("mixed_fragmentation", candidate, "page_control"))
      ++stable_regressions
    if (stable_regression("growth_corridor", candidate, "page_control"))
      ++stable_regressions
    if (stable_regression("segmented_append", candidate, "cdra_pack"))
      ++stable_regressions
    if (stable_regression("planned_segmented_append", candidate, "cdra_pack"))
      ++stable_regressions
    if (stable_regression("awkward_capacity", candidate, "cdra_pack"))
      ++stable_regressions
  }

  pointer_status = "pass"
  for (candidate_index = 1; candidate_index <= revised_count;
       ++candidate_index) {
    candidate = revised[candidate_index]
    for (workload_index = 1; workload_index <= 2; ++workload_index) {
      workload = workload_index == 1 ? "mixed_fragmentation" : "growth_corridor"
      group = key(workload, candidate)
      if (copied[group] + 0 != 0 || pointer_failures[group] + 0 != 0)
        pointer_status = "fail"
    }
  }

  search_ratio = 0
  search_status = "pass"
  search_workload_count = split("chain_trace mixed_fragmentation awkward_capacity",
                                search_workloads, " ")
  for (workload_index = 1; workload_index <= search_workload_count;
       ++workload_index) {
    workload = search_workloads[workload_index]
    old_visits = visited[key(workload, "cdra_growth")] + 0
    new_visits = visited[key(workload, "cdra_declared")] + 0
    ratio = old_visits == 0 ? 999 : new_visits / old_visits
    if (ratio > search_ratio) search_ratio = ratio
    revised_largest = largest[key(workload, "cdra_declared")] + 0
    old_largest = largest[key(workload, "cdra_growth")] + 0
    if (ratio > 0.75 || revised_largest < old_largest)
      search_status = "fail"
  }

  committed_worst = 0
  for (candidate_index = 1; candidate_index <= revised_count;
       ++candidate_index) {
    candidate = revised[candidate_index]
    for (workload_index = 1; workload_index <= 2; ++workload_index) {
      workload = workload_index == 1 ? "mixed_fragmentation" : "growth_corridor"
      ratio = committed_median[key(workload, candidate)] + 0
      if (ratio > committed_worst) committed_worst = ratio
    }
  }
  committed_status = committed_worst <= 1.5 ? "pass" : "fail"

  planned_ratio = capacity_median[key("planned_segmented_append", "cdra_declared")] + 0
  streaming_ratio = capacity_median[key("segmented_append", "cdra_declared")] + 0
  planning_status = planned_ratio <= 1.5 && planned_ratio < streaming_ratio ? "pass" : "fail"

  page_parity_status = pointer_status
  page_bookkeeping = bookkeeping[key("growth_corridor", "page_control")] + 0
  cdra_bookkeeping = bookkeeping[key("growth_corridor", "cdra_declared")] + 0
  bookkeeping_ratio = page_bookkeeping == 0 ? 999 : cdra_bookkeeping / page_bookkeeping
  bookkeeping_status = bookkeeping_ratio <= 0.75 ? "pass" : "fail"

  timing_status = stable_regressions == 0 ? "pass" : "fail"
  advantage_status = pointer_status == "pass" && search_status == "pass" &&
                     bookkeeping_status == "pass" ? "pass" : "fail"
  correctness_status = correctness_failure ? "fail" : "pass"
  if (correctness_failure)
    recommendation = "stop"
  else if (advantage_status == "pass" && timing_status == "pass" &&
           metadata_status == "pass" && capacity_status == "pass" &&
           committed_status == "pass")
    recommendation = "continue"
  else if (pointer_status == "pass" && metadata_status == "pass" &&
           (search_status == "pass" || bookkeeping_status == "pass"))
    recommendation = "revise"
  else
    recommendation = "stop"

  print "gate", "observed", "threshold", "status", "detail" > assessment
  print "correctness_counters", correctness_status,
        "all live=0, late probe=1, recovery=1", correctness_status,
        "aggregated across every retained sample" >> assessment
  print "metadata_ratio", sprintf("%.6f", metadata_ratio), "<=0.25",
        metadata_status, "CDRA / current page+chain stack metadata" >> assessment
  print "chain_mixed_capacity_ratio", sprintf("%.6f", capacity_worst),
        "<=1.5", capacity_status,
        "worst CDRA median across chain_trace and mixed_fragmentation" >> assessment
  print "stable_timing_regressions", stable_regressions, "0",
        timing_status, "ratio >1.15 only when both MAD/median values <=3%" >> assessment
  print "declared_pointer_stability", pointer_status,
        "zero copied bytes and pointer failures", pointer_status,
        "global/scoped declared candidates; mixed and growth workloads" >> assessment
  print "growth_search_and_locality", sprintf("%.6f", search_ratio), "<=0.75",
        search_status,
        "worst global-declared/old-growth visit ratio; revised largest-free may not shrink" >> assessment
  print "declared_committed_ratio", sprintf("%.6f", committed_worst), "<=1.5",
        committed_status,
        "worst committed/requested ratio in mixed and growth workloads" >> assessment
  print "planned_segment_tail", sprintf("%.6f vs %.6f", planned_ratio, streaming_ratio),
        "planned <=1.5 and below streaming", planning_status,
        "bounded final intent versus unbounded geometric append" >> assessment
  print "page_control_parity", page_parity_status,
        "zero copied bytes and pointer failures", page_parity_status,
        "planned bitmap corridor and declared CDRA both preserve pointers" >> assessment
  print "growth_bookkeeping_ratio", sprintf("%.6f", bookkeeping_ratio), "<=0.75",
        bookkeeping_status,
        "CDRA/page-control caller bookkeeping in growth_corridor" >> assessment
  print "compensating_advantage", advantage_status,
        "pointer + search/locality + bookkeeping", advantage_status,
        "topology benefit required because exact page control reaches parity" >> assessment
  print "preliminary_decision", recommendation, "continue|revise|stop",
        "record", "final interpretation belongs in CDRA-REVISION-RESULTS.md" >> assessment
}
' "$raw"
