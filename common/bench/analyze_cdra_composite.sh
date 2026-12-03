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
function metric_key(metric, group, position) {
  return metric SUBSEP group SUBSEP position
}
function sort_metric(metric, group, count, i, j, temporary) {
  for (i = 2; i <= count; ++i) {
    temporary = observations[metric_key(metric, group, i)]
    j = i - 1
    while (j >= 1 && observations[metric_key(metric, group, j)] > temporary) {
      observations[metric_key(metric, group, j + 1)] = \
          observations[metric_key(metric, group, j)]
      --j
    }
    observations[metric_key(metric, group, j + 1)] = temporary
  }
}
function median_metric(metric, group, count, middle) {
  middle = int(count / 2)
  if (count % 2)
    return observations[metric_key(metric, group, middle + 1)]
  return (observations[metric_key(metric, group, middle)] + \
          observations[metric_key(metric, group, middle + 1)]) / 2
}
function stable_regression(workload, candidate, baseline,
                           candidate_key, baseline_key, ratio) {
  candidate_key = key(workload, candidate)
  baseline_key = key(workload, baseline)
  if (!(candidate_key in median_time) || !(baseline_key in median_time)) {
    ++missing_timing_pairs
    return 0
  }
  ratio = median_time[candidate_key] / median_time[baseline_key]
  return noise[candidate_key] <= 3 && noise[baseline_key] <= 3 && ratio > 1.15
}
function emit_comparison(workload, candidate, baseline,
                         candidate_key, baseline_key, ratio, status) {
  candidate_key = key(workload, candidate)
  baseline_key = key(workload, baseline)
  if (!(candidate_key in median_time) || !(baseline_key in median_time)) return
  ratio = median_time[candidate_key] / median_time[baseline_key]
  status = "neutral"
  if (noise[candidate_key] > 3 || noise[baseline_key] > 3)
    status = "noisy"
  else if (ratio > 1.15)
    status = "regression"
  else if (ratio <= 0.90)
    status = "material_timing_win"
  print workload, candidate, baseline,
        sprintf("%.6f", median_time[candidate_key]),
        sprintf("%.6f", median_time[baseline_key]), sprintf("%.6f", ratio),
        sprintf("%.3f", noise[candidate_key]),
        sprintf("%.3f", noise[baseline_key]),
        sprintf("%.6f", median_app_capacity[candidate_key]),
        sprintf("%.6f", median_exact_capacity[candidate_key]),
        sprintf("%.6f", median_exact_capacity[baseline_key]),
        directory_used[candidate_key], directory_capacity[candidate_key],
        directory_provisioned[candidate_key],
        directory_provisioned[baseline_key], segments[candidate_key],
        segment_visits[candidate_key], visited[candidate_key],
        visited[baseline_key], largest[candidate_key], largest[baseline_key],
        status >> comparisons
}
NR == 1 {
  expected = "pair\tposition\tsample\tschema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tpeak_committed_bytes\tcopied_bytes\tcopy_move_constructors\tsaved_pointer_failures\tmetadata_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_entry_bytes\tdirectory_used_bytes\tdirectory_provisioned_bytes\tsegments_returned\tsegment_visits\tlargest_free_bytes\tlate_large_success\tvisited_units\tsplits\tcoalesces\texpansion_attempts\texpansion_successes\tallocation_calls\tfull_recovery\tchecksum"
  if ($0 != expected) {
    print "unexpected CDRA composite raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  if (NF != 37 || $4 != "cdra-composite-v1" || $7 + 0 <= 0 || \
      $8 + 0 <= 0 || $9 + 0 <= 0 || $10 + 0 <= 0) {
    print "invalid CDRA composite raw row at line " NR > "/dev/stderr"
    exit 3
  }
  group = key($5, $6)
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    workload_of[group] = $5
    variant_of[group] = $6
    requested[group] = $9
    allocator_requested[group] = $10
    returned[group] = $11
    committed[group] = $12
    peak[group] = $14
    peak_committed[group] = $15
    copied[group] = $16
    constructors[group] = $17
    pointer_failures[group] = $18
    metadata[group] = $19
    bookkeeping[group] = $20
    directory_used[group] = $21
    directory_capacity[group] = $22
    directory_entry_bytes[group] = $23
    directory_used_bytes[group] = $24
    directory_provisioned[group] = $25
    segments[group] = $26
    segment_visits[group] = $27
    largest[group] = $28
    visited[group] = $30
    splits[group] = $31
    coalesces[group] = $32
    allocation_calls[group] = $35
    checksum[group] = $37
    recovery_all[group] = 1
    late_all[group] = 1
    live_zero_all[group] = 1
    pointer_all[group] = 1
  }
  sample_index = ++sample_count[group]
  observations[metric_key("time", group, sample_index)] = ($8 + 0) / ($7 + 0)
  observations[metric_key("app", group, sample_index)] = ($11 + 0) / ($9 + 0)
  observations[metric_key("exact", group, sample_index)] = ($11 + 0) / ($10 + 0)
  observations[metric_key("commit", group, sample_index)] = ($12 + 0) / ($10 + 0)
  if ($13 + 0 != 0) live_zero_all[group] = 0
  if ($29 + 0 != 1) late_all[group] = 0
  if ($36 + 0 != 1) recovery_all[group] = 0
  if ($18 + 0 != 0) pointer_all[group] = 0
}
END {
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }

  print "workload", "variant", "samples", "median_ns_per_operation",
        "p95_ns_per_operation", "mad_ns_per_operation", "noise_percent",
        "median_returned_per_requested",
        "median_returned_per_allocator_requested",
        "median_committed_per_allocator_requested", "requested_bytes",
        "allocator_requested_bytes", "returned_bytes", "committed_bytes",
        "peak_owned_bytes", "peak_committed_bytes", "copied_bytes",
        "copy_move_constructors", "saved_pointer_failures", "metadata_bytes",
        "bookkeeping_bytes", "directory_used_entries", "directory_capacity",
        "directory_entry_bytes", "directory_used_bytes",
        "directory_provisioned_bytes", "segments_returned", "segment_visits",
        "largest_free_bytes", "late_large_success_all", "visited_units",
        "splits", "coalesces", "allocation_calls", "full_recovery_all",
        "checksum", "status" > summary

  for (group_index = 1; group_index <= group_count; ++group_index) {
    group = groups[group_index]
    count = sample_count[group]
    sort_metric("time", group, count)
    sort_metric("app", group, count)
    sort_metric("exact", group, count)
    sort_metric("commit", group, count)
    median_time[group] = median_metric("time", group, count)
    median_app_capacity[group] = median_metric("app", group, count)
    median_exact_capacity[group] = median_metric("exact", group, count)
    median_exact_commit[group] = median_metric("commit", group, count)
    p95_index = int(count * 0.95)
    if (p95_index < count * 0.95) ++p95_index
    if (p95_index < 1) p95_index = 1
    p95 = observations[metric_key("time", group, p95_index)]
    for (sample = 1; sample <= count; ++sample)
      observations[metric_key("deviation", group, sample)] = absolute( \
          observations[metric_key("time", group, sample)] - median_time[group])
    sort_metric("deviation", group, count)
    mad = median_metric("deviation", group, count)
    noise[group] = median_time[group] == 0 ? 0 : mad * 100 / median_time[group]
    status = "pass"
    if (!recovery_all[group] || !late_all[group] || !live_zero_all[group] || \
        !pointer_all[group])
      status = "fail"
    if (status == "fail") correctness_failure = 1
    print workload_of[group], variant_of[group], count,
          sprintf("%.6f", median_time[group]), sprintf("%.6f", p95),
          sprintf("%.6f", mad), sprintf("%.3f", noise[group]),
          sprintf("%.6f", median_app_capacity[group]),
          sprintf("%.6f", median_exact_capacity[group]),
          sprintf("%.6f", median_exact_commit[group]), requested[group],
          allocator_requested[group], returned[group], committed[group],
          peak[group], peak_committed[group], copied[group], constructors[group],
          pointer_failures[group], metadata[group], bookkeeping[group],
          directory_used[group], directory_capacity[group],
          directory_entry_bytes[group], directory_used_bytes[group],
          directory_provisioned[group], segments[group], segment_visits[group],
          largest[group], late_all[group], visited[group], splits[group],
          coalesces[group], allocation_calls[group], recovery_all[group],
          checksum[group], status >> summary
  }

  print "workload", "candidate", "baseline", "candidate_median_ns_per_op",
        "baseline_median_ns_per_op", "candidate_per_baseline",
        "candidate_noise_percent", "baseline_noise_percent",
        "candidate_returned_per_requested",
        "candidate_returned_per_allocator_requested",
        "baseline_returned_per_allocator_requested",
        "candidate_directory_used_entries", "candidate_directory_capacity",
        "candidate_directory_provisioned_bytes",
        "baseline_directory_provisioned_bytes", "candidate_segments_returned",
        "candidate_segment_visits", "candidate_visited_units",
        "baseline_visited_units", "candidate_largest_free_bytes",
        "baseline_largest_free_bytes", "timing_status" > comparisons

  standard_workload_count = split("raw_order chain_trace awkward_capacity", standard_workloads, " ")
  standard_baseline_count = split("page_direct page_control page_scatter chain_allocator cdra_pack cdra_declared", standard_baselines, " ")
  for (workload_index = 1; workload_index <= standard_workload_count; ++workload_index)
    for (candidate_index = 1; candidate_index <= 2; ++candidate_index) {
      candidate = candidate_index == 1 ? "composite4" : "composite32"
      for (baseline_index = 1; baseline_index <= standard_baseline_count; ++baseline_index)
        emit_comparison(standard_workloads[workload_index], candidate,
                        standard_baselines[baseline_index])
    }
  append_workload_count = split("segmented_append planned_segmented_append", append_workloads, " ")
  append_baseline_count = split("page_direct page_control page_scatter chain_allocator cdra_pack cdra_declared chain_int", append_baselines, " ")
  for (workload_index = 1; workload_index <= append_workload_count; ++workload_index)
    for (candidate_index = 1; candidate_index <= 2; ++candidate_index) {
      candidate = candidate_index == 1 ? "composite4" : "composite32"
      for (baseline_index = 1; baseline_index <= append_baseline_count; ++baseline_index)
        emit_comparison(append_workloads[workload_index], candidate,
                        append_baselines[baseline_index])
    }
  emit_comparison("segment_walk", "composite4", "composite32")

  frozen_count = split("raw_order chain_trace segmented_append planned_segmented_append awkward_capacity", frozen, " ")
  exact_status = "pass"
  tight_status = "pass"
  availability_status = "pass"
  pointer_status = "pass"
  max_tight_used = 0
  for (workload_index = 1; workload_index <= frozen_count; ++workload_index) {
    workload = frozen[workload_index]
    for (candidate_index = 1; candidate_index <= 2; ++candidate_index) {
      candidate = candidate_index == 1 ? "composite4" : "composite32"
      group = key(workload, candidate)
      if (!(group in median_time)) {
        availability_status = "fail"
        continue
      }
      if (absolute(median_exact_capacity[group] - 1) > 0.000000001 || \
          absolute(median_exact_commit[group] - 1) > 0.000000001)
        exact_status = "fail"
      if (copied[group] + 0 != 0 || pointer_failures[group] + 0 != 0)
        pointer_status = "fail"
    }
    group = key(workload, "composite4")
    if (directory_used[group] + 0 > max_tight_used)
      max_tight_used = directory_used[group] + 0
    if (directory_used[group] + 0 > 4 || directory_capacity[group] + 0 != 4)
      tight_status = "fail"
  }
  for (candidate_index = 1; candidate_index <= 2; ++candidate_index) {
    candidate = candidate_index == 1 ? "composite4" : "composite32"
    group = key("segment_walk", candidate)
    if (!(group in median_time)) availability_status = "fail"
    if (group in median_time)
      if (absolute(median_exact_capacity[group] - 1) > 0.000000001 || \
          absolute(median_exact_commit[group] - 1) > 0.000000001)
        exact_status = "fail"
  }

  composite_directory = directory_provisioned[key("raw_order", "composite4")] + 0
  scatter_directory = directory_provisioned[key("raw_order", "page_scatter")] + 0
  directory_status = "fail"
  if (composite_directory > 0 && scatter_directory > 0 && \
      composite_directory < scatter_directory)
    directory_status = "pass"
  directory_ratio = scatter_directory == 0 ? 999 : composite_directory / scatter_directory

  bookkeeping_status = "pass"
  bookkeeping_worst = 0
  locality_status = "pass"
  for (workload_index = 1; workload_index <= standard_workload_count; ++workload_index) {
    workload = standard_workloads[workload_index]
    composite_key = key(workload, "composite4")
    scatter_key = key(workload, "page_scatter")
    ratio = bookkeeping[scatter_key] + 0 == 0 ? 999 : \
            (bookkeeping[composite_key] + 0) / (bookkeeping[scatter_key] + 0)
    if (ratio > bookkeeping_worst) bookkeeping_worst = ratio
    if (ratio >= 1) bookkeeping_status = "fail"
    if (largest[composite_key] + 0 < largest[key(workload, "cdra_pack")] + 0)
      locality_status = "fail"
  }

  stable_regressions = 0
  for (workload_index = 1; workload_index <= standard_workload_count; ++workload_index)
    if (stable_regression(standard_workloads[workload_index], "composite4", "page_scatter"))
      ++stable_regressions
  for (workload_index = 1; workload_index <= append_workload_count; ++workload_index) {
    if (stable_regression(append_workloads[workload_index], "composite4", "chain_allocator"))
      ++stable_regressions
    if (stable_regression(append_workloads[workload_index], "composite4", "page_scatter"))
      ++stable_regressions
  }
  if (stable_regression("segment_walk", "composite4", "composite32"))
    ++stable_regressions
  timing_status = stable_regressions == 0 && missing_timing_pairs == 0 ? "pass" : "fail"

  correctness_status = correctness_failure ? "fail" : "pass"
  if (correctness_status == "fail" || exact_status == "fail" || \
      availability_status == "fail" || pointer_status == "fail")
    recommendation = "stop"
  else if (tight_status == "pass" && directory_status == "pass" && \
           bookkeeping_status == "pass" && locality_status == "pass" && \
           timing_status == "pass")
    recommendation = "continue"
  else if (tight_status == "pass" && directory_status == "pass" && \
           locality_status == "pass")
    recommendation = "revise"
  else
    recommendation = "stop"

  print "gate", "observed", "threshold", "status", "detail" > assessment
  print "correctness_counters", correctness_status,
        "all live=0, late probe=1, recovery=1, pointer failures=0",
        correctness_status, "aggregated across every retained sample" >> assessment
  print "frozen_trace_availability", availability_status,
        "all composite rows present", availability_status,
        "five frozen traces plus dedicated segment walk" >> assessment
  print "exact_allocator_capacity", exact_status,
        "returned/requested=1 and committed/requested=1", exact_status,
        "denominator is actual allocator requests; streaming application tail remains visible separately" >> assessment
  print "tight_directory_bound", max_tight_used, "<=4", tight_status,
        "maximum used ownership entries across frozen composite4 traces" >> assessment
  print "tight_directory_storage", sprintf("%.6f", directory_ratio), "<1",
        directory_status,
        sprintf("composite4/page-scatter provisioned bytes (%d/%d)", composite_directory, scatter_directory) >> assessment
  print "workload_bookkeeping_ratio", sprintf("%.6f", bookkeeping_worst), "<1",
        bookkeeping_status,
        "worst composite4/page-scatter bookkeeping on raw, chain, awkward traces" >> assessment
  print "pointer_and_copy_stability", pointer_status,
        "zero copied bytes and pointer failures", pointer_status,
        "both composite bounds across all frozen traces" >> assessment
  print "largest_free_locality", locality_status,
        "composite4 >= single-node CDRA pack", locality_status,
        "raw, chain, and awkward observation points" >> assessment
  print "stable_timing_regressions", stable_regressions, "0", timing_status,
        "ratio >1.15 only when both MAD/median values <=3%; missing formal pairs fail" >> assessment
  print "preliminary_decision", recommendation, "continue|revise|stop", "record",
        "final interpretation belongs in CDRA-COMPOSITE-RESULTS.md" >> assessment
}
' "$raw"
