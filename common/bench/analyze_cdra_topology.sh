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
    echo "analyzer outputs must not overwrite raw input" >&2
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
function comparison_ratio(workload, candidate, baseline,
                          candidate_key, baseline_key) {
  candidate_key = key(workload, candidate)
  baseline_key = key(workload, baseline)
  if (!(candidate_key in median_time) || !(baseline_key in median_time))
    return -1
  return median_time[candidate_key] / median_time[baseline_key]
}
function stable_above(workload, candidate, baseline, threshold,
                      candidate_key, baseline_key, ratio) {
  candidate_key = key(workload, candidate)
  baseline_key = key(workload, baseline)
  if (!(candidate_key in median_time) || !(baseline_key in median_time)) {
    ++missing_gate_pairs
    return 1
  }
  ratio = median_time[candidate_key] / median_time[baseline_key]
  return noise[candidate_key] <= 3 && noise[baseline_key] <= 3 && \
         ratio > threshold
}
function emit_comparison(workload, candidate, baseline,
                         candidate_key, baseline_key, ratio, status,
                         candidate_search, baseline_search) {
  candidate_key = key(workload, candidate)
  baseline_key = key(workload, baseline)
  if (!(candidate_key in median_time) || !(baseline_key in median_time)) return
  ratio = median_time[candidate_key] / median_time[baseline_key]
  status = "neutral"
  if (noise[candidate_key] > 3 || noise[baseline_key] > 3)
    status = "noisy"
  else if (ratio > 1.15)
    status = "regression"
  else if (ratio <= 0.75)
    status = "material_timing_win"
  candidate_search = envelope[candidate_key] + fallback[candidate_key] + \
                     frontier_reads[candidate_key]
  baseline_search = envelope[baseline_key] + fallback[baseline_key] + \
                    frontier_reads[baseline_key]
  print workload, candidate, baseline,
        sprintf("%.6f", median_time[candidate_key]),
        sprintf("%.6f", median_time[baseline_key]), sprintf("%.6f", ratio),
        sprintf("%.3f", noise[candidate_key]),
        sprintf("%.3f", noise[baseline_key]), metadata[candidate_key],
        frontier_bytes[candidate_key],
        metadata[candidate_key] + frontier_bytes[candidate_key],
        metadata[baseline_key] + frontier_bytes[baseline_key],
        observation[candidate_key], observation[baseline_key],
        candidate_search, baseline_search, plan_attempts[candidate_key],
        plan_attempts[baseline_key], claim_preflight[candidate_key],
        claim_preflight[baseline_key], claim_commit[candidate_key],
        claim_commit[baseline_key], release_parent[candidate_key],
        release_parent[baseline_key], segments[candidate_key],
        segments[baseline_key], largest[candidate_key], largest[baseline_key],
        status >> comparisons
}
NR == 1 {
  expected = "pair\tposition\tsample\tschema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_provisioned_bytes\tsegments_returned\telements_constructed\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tplan_attempts\tenvelope_visited_nodes\tfallback_visited_nodes\tclaim_preflight_nodes\tclaim_commit_nodes\trelease_parent_nodes\townership_validation_nodes\tfrontier_queries\tfrontier_order_reads\tfrontier_skipped_orders\tfrontier_capacity_rejections\tobservation_units\tfull_validation_state_reads\tsplit_operations\tcoalesce_operations\tlargest_free_bytes\tlate_large_success\tfull_recovery\trejection_observed\tchecksum"
  if ($0 != expected) {
    print "unexpected CDRA topology raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  if (NF != 47 || $4 != "cdra-topology-v1" || $7 + 0 <= 0 || \
      $8 + 0 <= 0) {
    print "invalid CDRA topology row at line " NR > "/dev/stderr"
    exit 3
  }
  group = key($5, $6)
  signature = ""
  for (field = 9; field <= 42; ++field)
    signature = signature SUBSEP $field
  for (field = 44; field <= 46; ++field)
    signature = signature SUBSEP $field
  # page_allocator deliberately varies its scatter placement between fresh
  # processes, so its largest-run query and derived checksum are observations,
  # not invariants. Every other group must retain both values exactly.
  if ($5 != "largest_query" || $6 != "page")
    signature = signature SUBSEP $43 SUBSEP $47
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    workload_of[group] = $5
    variant_of[group] = $6
    invariant_signature[group] = signature
    requested[group] = $9
    allocator_requested[group] = $10
    returned[group] = $11
    committed[group] = $12
    live[group] = $13
    peak[group] = $14
    metadata[group] = $15
    frontier_bytes[group] = $16
    bookkeeping[group] = $17
    directory_used[group] = $18
    directory_capacity[group] = $19
    directory_provisioned[group] = $20
    segments[group] = $21
    elements[group] = $22
    copies[group] = $23
    destructors[group] = $24
    pointer_failures[group] = $25
    allocations[group] = $26
    releases[group] = $27
    plan_attempts[group] = $28
    envelope[group] = $29
    fallback[group] = $30
    claim_preflight[group] = $31
    claim_commit[group] = $32
    release_parent[group] = $33
    ownership_validation[group] = $34
    frontier_queries[group] = $35
    frontier_reads[group] = $36
    frontier_skips[group] = $37
    frontier_rejections[group] = $38
    observation[group] = $39
    full_validation[group] = $40
    splits[group] = $41
    coalesces[group] = $42
    largest[group] = $43
    late[group] = $44
    recovery[group] = $45
    rejection[group] = $46
    checksum[group] = $47
    stable_invariants[group] = 1
  } else if (signature != invariant_signature[group]) {
    stable_invariants[group] = 0
  }
  sample_index = ++sample_count[group]
  observations[metric_key("time", group, sample_index)] = ($8 + 0) / ($7 + 0)
}
END {
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }

  print "workload", "variant", "samples", "median_ns_per_operation",
        "p95_ns_per_operation", "mad_ns_per_operation", "noise_percent",
        "requested_bytes", "allocator_requested_bytes", "returned_bytes",
        "committed_bytes", "live_bytes", "peak_owned_bytes", "metadata_bytes",
        "frontier_bytes", "bookkeeping_bytes", "directory_used_entries",
        "directory_capacity", "directory_provisioned_bytes",
        "segments_returned", "elements_constructed",
        "copy_move_constructors", "destructor_calls",
        "saved_pointer_failures", "allocation_calls", "release_calls",
        "plan_attempts", "envelope_visited_nodes", "fallback_visited_nodes",
        "claim_preflight_nodes", "claim_commit_nodes", "release_parent_nodes",
        "ownership_validation_nodes", "frontier_queries",
        "frontier_order_reads", "frontier_skipped_orders",
        "frontier_capacity_rejections", "observation_units",
        "full_validation_state_reads", "split_operations",
        "coalesce_operations", "largest_free_bytes", "late_large_success",
        "full_recovery", "rejection_observed", "checksum", "status" > summary

  for (group_index = 1; group_index <= group_count; ++group_index) {
    group = groups[group_index]
    count = sample_count[group]
    sort_metric("time", group, count)
    median_time[group] = median_metric("time", group, count)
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
    if (!stable_invariants[group] || live[group] + 0 != 0 || \
        copies[group] + 0 != 0 || pointer_failures[group] + 0 != 0 || \
        destructors[group] + 0 != elements[group] + 0 || late[group] + 0 != 1 || \
        recovery[group] + 0 != 1 || returned[group] != committed[group] || \
        (returned[group] + 0 != 0 && returned[group] != allocator_requested[group]))
      status = "fail"
    if (status == "fail") correctness_failure = 1
    print workload_of[group], variant_of[group], count,
          sprintf("%.6f", median_time[group]), sprintf("%.6f", p95),
          sprintf("%.6f", mad), sprintf("%.3f", noise[group]), requested[group],
          allocator_requested[group], returned[group], committed[group],
          live[group], peak[group], metadata[group], frontier_bytes[group],
          bookkeeping[group], directory_used[group], directory_capacity[group],
          directory_provisioned[group], segments[group], elements[group],
          copies[group], destructors[group], pointer_failures[group],
          allocations[group], releases[group], plan_attempts[group],
          envelope[group], fallback[group], claim_preflight[group],
          claim_commit[group], release_parent[group], ownership_validation[group],
          frontier_queries[group], frontier_reads[group], frontier_skips[group],
          frontier_rejections[group], observation[group], full_validation[group],
          splits[group], coalesces[group], largest[group], late[group],
          recovery[group], rejection[group], checksum[group], status >> summary
  }

  print "workload", "candidate", "baseline",
        "candidate_median_ns_per_op", "baseline_median_ns_per_op",
        "candidate_per_baseline", "candidate_noise_percent",
        "baseline_noise_percent", "candidate_metadata_bytes",
        "candidate_frontier_bytes", "candidate_total_metadata_bytes",
        "baseline_total_metadata_bytes", "candidate_observation_units",
        "baseline_observation_units", "candidate_search_units",
        "baseline_search_units", "candidate_plan_attempts",
        "baseline_plan_attempts", "candidate_claim_preflight_nodes",
        "baseline_claim_preflight_nodes", "candidate_claim_commit_nodes",
        "baseline_claim_commit_nodes", "candidate_release_parent_nodes",
        "baseline_release_parent_nodes", "candidate_segments_returned",
        "baseline_segments_returned", "candidate_largest_free_bytes",
        "baseline_largest_free_bytes", "timing_status" > comparisons

  frontier_workloads[1] = "cold_initialize"
  frontier_workloads[2] = "available_preflight"
  frontier_workloads[3] = "exhausted_preflight"
  frontier_workloads[4] = "exact_cycle"
  frontier_workloads[5] = "composite_cycle"
  frontier_workloads[6] = "fragmented_cycle"
  frontier_workloads[7] = "largest_query"
  frontier_workloads[8] = "full_validation"
  frontier_workloads[9] = "builder_lifecycle"
  frontier_workloads[10] = "builder_cursor"
  frontier_workloads[11] = "raw_lifecycle"
  frontier_workloads[12] = "raw_cursor"
  for (i = 1; i <= 12; ++i)
    emit_comparison(frontier_workloads[i], "frontier", "packed")

  page_workloads[1] = "cold_initialize"
  page_workloads[2] = "exact_cycle"
  page_workloads[3] = "composite_cycle"
  page_workloads[4] = "fragmented_cycle"
  page_workloads[5] = "largest_query"
  page_workloads[6] = "builder_lifecycle"
  page_workloads[7] = "builder_cursor"
  page_workloads[8] = "raw_lifecycle"
  page_workloads[9] = "raw_cursor"
  for (i = 1; i <= 9; ++i) {
    emit_comparison(page_workloads[i], "packed", "page")
    emit_comparison(page_workloads[i], "frontier", "page")
  }

  expected_groups = 33
  matrix_ok = group_count == expected_groups
  for (group_index = 1; group_index <= group_count; ++group_index)
    if (sample_count[groups[group_index]] < 3) matrix_ok = 0

  storage_ok = 1
  storage_ratio = 0
  for (i = 1; i <= 12; ++i) {
    group = key(frontier_workloads[i], "frontier")
    if (!(group in metadata) || metadata[group] + 0 == 0) {
      storage_ok = 0
      continue
    }
    ratio = frontier_bytes[group] / metadata[group]
    if (ratio > storage_ratio) storage_ratio = ratio
    if (frontier_bytes[group] + 0 == 0 || ratio >= 0.002) storage_ok = 0
  }

  equivalence_ok = 1
  for (i = 1; i <= 12; ++i) {
    lhs = key(frontier_workloads[i], "frontier")
    rhs = key(frontier_workloads[i], "packed")
    if (!(lhs in checksum) || !(rhs in checksum) || checksum[lhs] != checksum[rhs] || \
        requested[lhs] != requested[rhs] || \
        allocator_requested[lhs] != allocator_requested[rhs] || \
        returned[lhs] != returned[rhs] || segments[lhs] != segments[rhs] || \
        largest[lhs] != largest[rhs])
      equivalence_ok = 0
  }

  exhausted_candidate = key("exhausted_preflight", "frontier")
  exhausted_baseline = key("exhausted_preflight", "packed")
  exhausted_ratio = comparison_ratio("exhausted_preflight", "frontier", "packed")
  exhausted_candidate_work = envelope[exhausted_candidate] + \
      fallback[exhausted_candidate] + frontier_reads[exhausted_candidate]
  exhausted_baseline_work = envelope[exhausted_baseline] + \
      fallback[exhausted_baseline] + frontier_reads[exhausted_baseline]
  exhausted_ok = exhausted_ratio >= 0 && \
      (exhausted_ratio <= 0.75 || \
       exhausted_candidate_work * 4 <= exhausted_baseline_work) && \
      rejection[exhausted_candidate] > 0 && \
      frontier_rejections[exhausted_candidate] > 0

  largest_candidate = key("largest_query", "frontier")
  largest_baseline = key("largest_query", "packed")
  largest_ratio = comparison_ratio("largest_query", "frontier", "packed")
  largest_ok = largest_ratio >= 0 && largest_ratio <= 0.75 && \
      observation[largest_candidate] < observation[largest_baseline]

  fragmented_candidate = key("fragmented_cycle", "frontier")
  fragmented_baseline = key("fragmented_cycle", "packed")
  fragmented_ok = segments[fragmented_candidate] == segments[fragmented_baseline] && \
      largest[fragmented_candidate] == largest[fragmented_baseline] && \
      checksum[fragmented_candidate] == checksum[fragmented_baseline] && \
      envelope[fragmented_candidate] < envelope[fragmented_baseline]

  validation_candidate = key("full_validation", "frontier")
  validation_baseline = key("full_validation", "packed")
  validation_ok = full_validation[validation_candidate] == \
                      full_validation[validation_baseline] && \
                  checksum[validation_candidate] == checksum[validation_baseline]

  application_regressions = 0
  application_regressions += stable_above("builder_lifecycle", "frontier", "packed", 1.10)
  application_regressions += stable_above("builder_cursor", "frontier", "packed", 1.10)
  application_regressions += stable_above("raw_lifecycle", "frontier", "packed", 1.10)
  application_regressions += stable_above("raw_cursor", "frontier", "packed", 1.10)

  packed_page_regressions = 0
  packed_page_regressions += stable_above("builder_lifecycle", "packed", "page", 1.15)
  packed_page_regressions += stable_above("builder_cursor", "packed", "page", 1.15)
  packed_page_regressions += stable_above("raw_lifecycle", "packed", "page", 1.15)
  packed_page_regressions += stable_above("raw_cursor", "packed", "page", 1.15)

  core_ratio = 0
  core_names[1] = "exact_cycle"
  core_names[2] = "composite_cycle"
  core_names[3] = "fragmented_cycle"
  for (i = 1; i <= 3; ++i) {
    ratio = comparison_ratio(core_names[i], "frontier", "packed")
    if (ratio > core_ratio) core_ratio = ratio
  }

  print "gate", "observed", "threshold", "status", "detail" > assessment
  print "correctness_and_recovery", correctness_failure ? "fail" : "pass",
        "all invariant/capacity/lifetime/recovery checks",
        correctness_failure ? "fail" : "pass",
        "aggregated across every retained sample" >> assessment
  print "matrix_availability", group_count "/" expected_groups,
        expected_groups "/" expected_groups, matrix_ok ? "pass" : "fail",
        "all applicable workload/variant groups with at least three samples" >> assessment
  print "frontier_storage_ratio", sprintf("%.6f", storage_ratio), "<0.002",
        storage_ok ? "pass" : "fail",
        "frontier bytes divided by primary packed-tree metadata" >> assessment
  print "deterministic_equivalence", equivalence_ok ? "pass" : "fail",
        "same requests, capacity, regions, segments, largest free, and checksums",
        equivalence_ok ? "pass" : "fail",
        "frontier pruning must not change placement or payload behavior" >> assessment
  print "exhausted_preflight_reduction",
        sprintf("time=%.6f,work=%.0f/%.0f", exhausted_ratio,
                exhausted_candidate_work, exhausted_baseline_work),
        "time<=0.75 or work<=0.25, with explicit rejection", exhausted_ok ? "pass" : "fail",
        "64 isolated free leaves, impossible 65-leaf request" >> assessment
  print "largest_query_reduction",
        sprintf("time=%.6f,work=%.0f/%.0f", largest_ratio,
                observation[largest_candidate], observation[largest_baseline]),
        "time<=0.75 and fewer observation units", largest_ok ? "pass" : "fail",
        "fast summary query versus full structural snapshot" >> assessment
  print "fragmented_placement", fragmented_ok ? "pass" : "fail",
        "same five segments/largest-free/checksum and fewer envelope visits",
        fragmented_ok ? "pass" : "fail",
        "genuine alternating-leaf fallback" >> assessment
  print "full_validation_equivalence", validation_ok ? "pass" : "fail",
        "same state-read count and result", validation_ok ? "pass" : "fail",
        "summary attachment does not weaken structural validation" >> assessment
  print "summary_application_regressions", application_regressions, "0 stable >1.10",
        application_regressions == 0 && missing_gate_pairs == 0 ? "pass" : "fail",
        "builder and raw lifecycle/cursor versus legacy packed CDRA" >> assessment
  print "frontier_core_mutation_worst_ratio", sprintf("%.6f", core_ratio), "record",
        "record", "worst exact/composite/fragmented frontier-to-packed timing ratio" >> assessment
  print "packed_page_application_regressions", packed_page_regressions,
        "record stable >1.15", "record",
        "diagnoses corrected builder/raw paths; not a frontier-summary gate" >> assessment
  structural_ok = !correctness_failure && matrix_ok && storage_ok && \
                  equivalence_ok && exhausted_ok && largest_ok && \
                  fragmented_ok && validation_ok
  if (!structural_ok)
    decision = "stop"
  else if (application_regressions != 0 || missing_gate_pairs != 0)
    decision = "revise"
  else
    decision = "continue"
  print "grouped_leaf_candidate", "not_justified_by_summary_harness", "record", "record",
        "final cross-geometry interpretation belongs in CDRA-4K-TOPOLOGY-RESULTS.md" >> assessment
  print "preliminary_frontier_decision", decision, "continue|revise|stop", "record",
        "final interpretation belongs in CDRA-4K-TOPOLOGY-RESULTS.md" >> assessment
}
' "$raw"
