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
    ++stable_regressions
  } else if (ratio <= 0.90) {
    status = "material_timing_win"
  }
  copy_status = "none"
  if (copied[candidate_key] < copied[baseline_key] &&
      pointer_failures[candidate_key] == 0 && copied[baseline_key] > 0) {
    copy_status = "exact_copy_win"
    topology_advantage = 1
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
  expected = "pair\tposition\tsample\tschema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\treturned_bytes\tlive_bytes\tpeak_owned_bytes\tcopied_bytes\tcopy_move_constructors\tsaved_pointer_failures\tmetadata_bytes\tbookkeeping_bytes\tlargest_free_bytes\tlate_large_success\tvisited_units\tsplits\tcoalesces\texpansion_attempts\texpansion_successes\tallocation_calls\tfull_recovery\tchecksum"
  if ($0 != expected) {
    print "unexpected CDRA raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  if (NF != 27 || $4 != "cdra-v1" || $7 + 0 <= 0 || $8 + 0 <= 0) {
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
    peak[group] = $12
    copied[group] = $13
    constructors[group] = $14
    pointer_failures[group] = $15
    metadata[group] = $16
    bookkeeping[group] = $17
    largest[group] = $18
    visited[group] = $20
    splits[group] = $21
    coalesces[group] = $22
    expansion_attempts[group] = $23
    expansion_successes[group] = $24
    allocation_calls[group] = $25
    checksum[group] = $27
    recovery_all[group] = 1
    late_all[group] = 1
    live_zero_all[group] = 1
  }
  sample_index = ++sample_count[group]
  values[group SUBSEP sample_index] = ($8 + 0) / ($7 + 0)
  capacity_values[group SUBSEP sample_index] = ($10 + 0) / ($9 + 0)
  if ($11 + 0 != 0) live_zero_all[group] = 0
  if ($19 + 0 != 1) late_all[group] = 0
  if ($26 + 0 != 1) recovery_all[group] = 0
}
END {
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }

  print "workload", "variant", "samples", "median_ns_per_operation",
        "p95_ns_per_operation", "mad_ns_per_operation", "noise_percent",
        "median_returned_per_requested", "requested_bytes", "returned_bytes",
        "peak_owned_bytes", "copied_bytes", "copy_move_constructors",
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

    status = recovery_all[group] && late_all[group] && live_zero_all[group] ? "pass" : "fail"
    if (status == "fail") correctness_failure = 1
    print workload_of[group], variant_of[group], count,
          sprintf("%.6f", median), sprintf("%.6f", p95[group]),
          sprintf("%.6f", mad[group]), sprintf("%.3f", noise[group]),
          sprintf("%.6f", capacity_median[group]), requested[group],
          returned[group], peak[group], copied[group], constructors[group],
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
  workload_count = split("raw_order chain_trace mixed_fragmentation growth_corridor segmented_append awkward_capacity",
                         workloads, " ")
  for (workload_index = 1; workload_index <= workload_count;
       ++workload_index) {
    for (candidate_index = 1; candidate_index <= 2; ++candidate_index) {
      candidate = candidate_index == 1 ? "cdra_pack" : "cdra_growth"
      for (baseline_index = 1; baseline_index <= baseline_count;
           ++baseline_index)
        emit_comparison(workloads[workload_index], candidate,
                        baselines[baseline_index])
      if (workloads[workload_index] == "segmented_append")
        emit_comparison(workloads[workload_index], candidate, "chain_int")
    }
  }

  cdra_metadata = metadata[key("raw_order", "cdra_pack")] + 0
  stack_metadata = metadata[key("raw_order", "chain_allocator")] + 0
  metadata_ratio = stack_metadata == 0 ? 999 : cdra_metadata / stack_metadata
  metadata_status = metadata_ratio <= 0.25 ? "pass" : "fail"

  capacity_status = "pass"
  capacity_worst = 0
  for (candidate_index = 1; candidate_index <= 2; ++candidate_index) {
    candidate = candidate_index == 1 ? "cdra_pack" : "cdra_growth"
    for (workload_index = 1; workload_index <= 2; ++workload_index) {
      workload = workload_index == 1 ? "chain_trace" : "mixed_fragmentation"
      group = key(workload, candidate)
      if (capacity_median[group] > capacity_worst)
        capacity_worst = capacity_median[group]
      if (capacity_median[group] > 1.5) capacity_status = "fail"
    }
  }

  stable_regressions += 0
  topology_advantage += 0
  timing_status = stable_regressions == 0 ? "pass" : "fail"
  advantage_status = topology_advantage ? "pass" : "fail"
  correctness_status = correctness_failure ? "fail" : "pass"
  if (correctness_failure)
    recommendation = "stop"
  else if (topology_advantage && stable_regressions == 0 &&
           metadata_status == "pass" && capacity_status == "pass")
    recommendation = "continue"
  else if (topology_advantage)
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
  print "topology_copy_advantage", topology_advantage, ">=1",
        advantage_status,
        "candidate copied fewer bytes with zero saved-pointer failures" >> assessment
  print "preliminary_decision", recommendation, "continue|revise|stop",
        "record", "final interpretation belongs in CDRA-RESULTS.md" >> assessment
}
' "$raw"
