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
        bookkeeping[candidate_key] + directory_provisioned[candidate_key],
        bookkeeping[baseline_key] + directory_provisioned[baseline_key],
        directory_used[candidate_key], directory_required[candidate_key],
        directory_capacity[candidate_key],
        directory_provisioned[candidate_key],
        directory_provisioned[baseline_key], segments[candidate_key],
        full_validations[candidate_key], cursor_creations[candidate_key],
        cursor_transitions[candidate_key], indexed_scans[candidate_key],
        visited[candidate_key], visited[baseline_key], largest[candidate_key],
        largest[baseline_key], status >> comparisons
}
NR == 1 {
  expected = "pair\tposition\tsample\tschema\tworkload\tvariant\toperations\telapsed_ns\telements_constructed\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tcopied_bytes\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tmetadata_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_required_entries\tdirectory_capacity\tdirectory_entry_bytes\tdirectory_used_bytes\tdirectory_provisioned_bytes\tsegments_returned\tsegment_visits\tfull_token_validations\tcursor_creations\tcursor_segment_transitions\tindexed_lookups\tindexed_segment_scans\tlargest_free_bytes\tlate_large_success\tvisited_units\tsplits\tcoalesces\tallocation_calls\trelease_calls\tfragmentation_claims\trejection_observed\tfull_recovery\tchecksum"
  if ($0 != expected) {
    print "unexpected CDRA planned-builder raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  if (NF != 45 || $4 != "cdra-builder-v1" || $7 + 0 <= 0 || \
      $8 + 0 <= 0 || $10 + 0 <= 0 || $11 + 0 <= 0) {
    print "invalid CDRA planned-builder raw row at line " NR > "/dev/stderr"
    exit 3
  }
  group = key($5, $6)
  signature = ""
  for (field = 9; field <= 34; ++field)
    signature = signature SUBSEP $field
  for (field = 40; field <= 43; ++field)
    signature = signature SUBSEP $field
  signature = signature SUBSEP $45
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    workload_of[group] = $5
    variant_of[group] = $6
    invariant_signature[group] = signature
    elements[group] = $9
    requested[group] = $10
    allocator_requested[group] = $11
    returned[group] = $12
    committed[group] = $13
    peak[group] = $15
    copied[group] = $16
    copy_moves[group] = $17
    destructors[group] = $18
    pointer_failures[group] = $19
    metadata[group] = $20
    bookkeeping[group] = $21
    directory_used[group] = $22
    directory_required[group] = $23
    directory_capacity[group] = $24
    directory_entry_bytes[group] = $25
    directory_used_bytes[group] = $26
    directory_provisioned[group] = $27
    segments[group] = $28
    segment_visits[group] = $29
    full_validations[group] = $30
    cursor_creations[group] = $31
    cursor_transitions[group] = $32
    indexed_lookups[group] = $33
    indexed_scans[group] = $34
    largest[group] = $35
    visited[group] = $37
    splits[group] = $38
    coalesces[group] = $39
    allocation_calls[group] = $40
    release_calls[group] = $41
    fragmentation_claims[group] = $42
    rejection[group] = $43
    checksum[group] = $45
    recovery_all[group] = 1
    late_all[group] = 1
    live_zero_all[group] = 1
    stable_invariants[group] = 1
  } else if (signature != invariant_signature[group]) {
    stable_invariants[group] = 0
  }
  sample_index = ++sample_count[group]
  observations[metric_key("time", group, sample_index)] = ($8 + 0) / ($7 + 0)
  observations[metric_key("app", group, sample_index)] = ($12 + 0) / ($10 + 0)
  observations[metric_key("exact", group, sample_index)] = ($12 + 0) / ($11 + 0)
  observations[metric_key("commit", group, sample_index)] = ($13 + 0) / ($11 + 0)
  observations[metric_key("largest", group, sample_index)] = $35 + 0
  observations[metric_key("visited", group, sample_index)] = $37 + 0
  observations[metric_key("splits", group, sample_index)] = $38 + 0
  observations[metric_key("coalesces", group, sample_index)] = $39 + 0
  if ($14 + 0 != 0) live_zero_all[group] = 0
  if ($36 + 0 != 1) late_all[group] = 0
  if ($44 + 0 != 1) recovery_all[group] = 0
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
        "median_committed_per_allocator_requested", "elements_constructed",
        "requested_bytes", "allocator_requested_bytes", "returned_bytes",
        "committed_bytes", "peak_owned_bytes", "copied_bytes",
        "copy_move_constructors", "destructor_calls",
        "saved_pointer_failures", "metadata_bytes", "bookkeeping_bytes",
        "directory_used_entries", "directory_required_entries",
        "directory_capacity", "directory_entry_bytes",
        "directory_used_bytes", "directory_provisioned_bytes",
        "segments_returned", "segment_visits", "full_token_validations",
        "cursor_creations", "cursor_segment_transitions", "indexed_lookups",
        "indexed_segment_scans", "largest_free_bytes",
        "late_large_success_all", "visited_units", "splits", "coalesces",
        "allocation_calls", "release_calls", "fragmentation_claims",
        "rejection_observed", "full_recovery_all", "checksum", "status" > summary

  for (group_index = 1; group_index <= group_count; ++group_index) {
    group = groups[group_index]
    count = sample_count[group]
    sort_metric("time", group, count)
    sort_metric("app", group, count)
    sort_metric("exact", group, count)
    sort_metric("commit", group, count)
    sort_metric("largest", group, count)
    sort_metric("visited", group, count)
    sort_metric("splits", group, count)
    sort_metric("coalesces", group, count)
    median_time[group] = median_metric("time", group, count)
    median_app_capacity[group] = median_metric("app", group, count)
    median_exact_capacity[group] = median_metric("exact", group, count)
    median_exact_commit[group] = median_metric("commit", group, count)
    largest[group] = median_metric("largest", group, count)
    visited[group] = median_metric("visited", group, count)
    splits[group] = median_metric("splits", group, count)
    coalesces[group] = median_metric("coalesces", group, count)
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
        !stable_invariants[group] || copied[group] + 0 != 0 || \
        copy_moves[group] + 0 != 0 || pointer_failures[group] + 0 != 0 || \
        destructors[group] + 0 != elements[group] + 0)
      status = "fail"
    if (status == "fail") correctness_failure = 1
    print workload_of[group], variant_of[group], count,
          sprintf("%.6f", median_time[group]), sprintf("%.6f", p95),
          sprintf("%.6f", mad), sprintf("%.3f", noise[group]),
          sprintf("%.6f", median_app_capacity[group]),
          sprintf("%.6f", median_exact_capacity[group]),
          sprintf("%.6f", median_exact_commit[group]), elements[group],
          requested[group], allocator_requested[group], returned[group],
          committed[group], peak[group], copied[group], copy_moves[group],
          destructors[group], pointer_failures[group], metadata[group],
          bookkeeping[group], directory_used[group], directory_required[group],
          directory_capacity[group], directory_entry_bytes[group],
          directory_used_bytes[group], directory_provisioned[group],
          segments[group], segment_visits[group], full_validations[group],
          cursor_creations[group], cursor_transitions[group],
          indexed_lookups[group], indexed_scans[group],
          sprintf("%.0f", largest[group]), late_all[group],
          sprintf("%.0f", visited[group]), sprintf("%.0f", splits[group]),
          sprintf("%.0f", coalesces[group]),
          allocation_calls[group], release_calls[group],
          fragmentation_claims[group], rejection[group], recovery_all[group],
          checksum[group], status >> summary
  }

  print "workload", "candidate", "baseline",
        "candidate_median_ns_per_op", "baseline_median_ns_per_op",
        "candidate_per_baseline", "candidate_noise_percent",
        "baseline_noise_percent", "candidate_returned_per_requested",
        "candidate_returned_per_allocator_requested",
        "baseline_returned_per_allocator_requested",
        "candidate_total_bookkeeping_bytes", "baseline_total_bookkeeping_bytes",
        "candidate_directory_used_entries",
        "candidate_directory_required_entries", "candidate_directory_capacity",
        "candidate_directory_provisioned_bytes",
        "baseline_directory_provisioned_bytes", "candidate_segments_returned",
        "candidate_full_token_validations", "candidate_cursor_creations",
        "candidate_cursor_segment_transitions",
        "candidate_indexed_segment_scans", "candidate_visited_units",
        "baseline_visited_units", "candidate_largest_free_bytes",
        "baseline_largest_free_bytes", "timing_status" > comparisons

  normal_baseline_count = split("raw_composite4 page_scatter chain_allocator chain_int cdra_single", normal_baselines, " ")
  for (workload_index = 1; workload_index <= 2; ++workload_index) {
    workload = workload_index == 1 ? "lifecycle" : "cursor_walk"
    for (baseline_index = 1; baseline_index <= normal_baseline_count; ++baseline_index)
      emit_comparison(workload, "builder4", normal_baselines[baseline_index])
    emit_comparison(workload, "builder4", "builder32")
  }
  indexed_baseline_count = split("raw_composite4 page_scatter chain_allocator cdra_single", indexed_baselines, " ")
  for (baseline_index = 1; baseline_index <= indexed_baseline_count; ++baseline_index)
    emit_comparison("indexed_lookup", "builder4", indexed_baselines[baseline_index])
  emit_comparison("indexed_lookup", "builder4", "builder32")
  emit_comparison("fragmented_fallback", "builder32", "raw_composite32")
  emit_comparison("fragmented_fallback", "builder32", "page_scatter")

  availability_status = group_count == 24 ? "pass" : "fail"
  expected_group_list = "lifecycle|builder4 lifecycle|builder32 lifecycle|raw_composite4 lifecycle|page_scatter lifecycle|chain_allocator lifecycle|chain_int lifecycle|cdra_single cursor_walk|builder4 cursor_walk|builder32 cursor_walk|raw_composite4 cursor_walk|page_scatter cursor_walk|chain_allocator cursor_walk|chain_int cursor_walk|cdra_single indexed_lookup|builder4 indexed_lookup|builder32 indexed_lookup|raw_composite4 indexed_lookup|page_scatter indexed_lookup|chain_allocator indexed_lookup|cdra_single fragmented_fallback|builder32 fragmented_fallback|raw_composite32 fragmented_fallback|page_scatter fragmented_fallback|builder4_reject"
  expected_group_count = split(expected_group_list, expected_groups, " ")
  for (expected_index = 1; expected_index <= expected_group_count; ++expected_index)
    if (!(expected_groups[expected_index] in median_time))
      availability_status = "fail"

  exact_status = "pass"
  pointer_status = "pass"
  builder_group_list = "lifecycle|builder4 cursor_walk|builder4 indexed_lookup|builder4 lifecycle|builder32 cursor_walk|builder32 indexed_lookup|builder32 fragmented_fallback|builder32"
  builder_group_count = split(builder_group_list, builder_groups, " ")
  for (builder_index = 1; builder_index <= builder_group_count; ++builder_index) {
    group = builder_groups[builder_index]
    if (!(group in median_time)) {
      exact_status = "fail"
      continue
    }
    if (absolute(median_exact_capacity[group] - 1) > 0.000000001 || \
        absolute(median_exact_commit[group] - 1) > 0.000000001)
      exact_status = "fail"
    if (copied[group] + 0 != 0 || copy_moves[group] + 0 != 0 || \
        pointer_failures[group] + 0 != 0)
      pointer_status = "fail"
  }

  tight_status = "pass"
  max_tight_used = 0
  max_tight_required = 0
  tight_group_list = "lifecycle|builder4 cursor_walk|builder4 indexed_lookup|builder4"
  tight_group_count = split(tight_group_list, tight_groups, " ")
  for (tight_index = 1; tight_index <= tight_group_count; ++tight_index) {
    group = tight_groups[tight_index]
    if (directory_used[group] + 0 > max_tight_used)
      max_tight_used = directory_used[group] + 0
    if (directory_required[group] + 0 > max_tight_required)
      max_tight_required = directory_required[group] + 0
    if (directory_used[group] + 0 > 4 || directory_required[group] + 0 > 4 || \
        directory_capacity[group] + 0 != 4)
      tight_status = "fail"
  }

  fragment_key = key("fragmented_fallback", "builder32")
  reject_key = key("fragmented_fallback", "builder4_reject")
  adversarial_status = "pass"
  if (directory_used[fragment_key] + 0 != 5 || \
      directory_required[fragment_key] + 0 != 5 || \
      directory_capacity[fragment_key] + 0 != 32 || \
      directory_required[reject_key] + 0 != 5 || \
      directory_capacity[reject_key] + 0 != 4 || \
      rejection[reject_key] + 0 != allocation_calls[reject_key] + 0 || \
      returned[reject_key] + 0 != 0 || elements[reject_key] + 0 != 0)
    adversarial_status = "fail"

  cursor_status = "pass"
  cursor_group_list = "cursor_walk|builder4 cursor_walk|builder32 fragmented_fallback|builder32"
  cursor_group_count = split(cursor_group_list, cursor_groups, " ")
  for (cursor_index = 1; cursor_index <= cursor_group_count; ++cursor_index) {
    group = cursor_groups[cursor_index]
    if (cursor_creations[group] + 0 != allocation_calls[group] + 0 || \
        cursor_transitions[group] + 0 != \
            segments[group] + 0 - allocation_calls[group] + 0 || \
        full_validations[group] + 0 != allocation_calls[group] * 3)
      cursor_status = "fail"
  }
  indexed_key = key("indexed_lookup", "builder4")
  indexed_model_status = "pass"
  if (full_validations[indexed_key] + 0 != \
      indexed_lookups[indexed_key] + 2 * allocation_calls[indexed_key])
    indexed_model_status = "fail"

  builder_directory = directory_provisioned[key("lifecycle", "builder4")] + 0
  scatter_directory = directory_provisioned[key("lifecycle", "page_scatter")] + 0
  directory_status = builder_directory > 0 && scatter_directory > 0 && \
                     builder_directory < scatter_directory ? "pass" : "fail"
  directory_ratio = scatter_directory == 0 ? 999 : \
                    builder_directory / scatter_directory

  bookkeeping_status = "pass"
  bookkeeping_worst = 0
  for (workload_index = 1; workload_index <= 2; ++workload_index) {
    workload = workload_index == 1 ? "lifecycle" : "cursor_walk"
    builder_key = key(workload, "builder4")
    chain_key = key(workload, "chain_int")
    builder_total = bookkeeping[builder_key] + directory_provisioned[builder_key]
    chain_total = bookkeeping[chain_key] + directory_provisioned[chain_key]
    ratio = chain_total == 0 ? 999 : builder_total / chain_total
    if (ratio > bookkeeping_worst) bookkeeping_worst = ratio
    if (ratio >= 1) bookkeeping_status = "fail"
  }

  locality_status = "pass"
  if (largest[fragment_key] + 0 < \
          largest[key("fragmented_fallback", "raw_composite32")] + 0 || \
      largest[fragment_key] + 0 < \
          largest[key("fragmented_fallback", "page_scatter")] + 0)
    locality_status = "fail"

  stable_regressions = 0
  for (workload_index = 1; workload_index <= 2; ++workload_index) {
    workload = workload_index == 1 ? "lifecycle" : "cursor_walk"
    if (stable_regression(workload, "builder4", "raw_composite4"))
      ++stable_regressions
    if (stable_regression(workload, "builder4", "page_scatter"))
      ++stable_regressions
  }
  if (stable_regression("fragmented_fallback", "builder32", "raw_composite32"))
    ++stable_regressions
  if (stable_regression("fragmented_fallback", "builder32", "page_scatter"))
    ++stable_regressions
  timing_status = stable_regressions == 0 && missing_timing_pairs == 0 ? \
                  "pass" : "fail"

  batch_status = "defer"
  cursor_key = key("cursor_walk", "builder4")
  if (segments[cursor_key] + 0 <= allocation_calls[cursor_key] + 0 || \
      allocation_calls[cursor_key] + 0 != release_calls[cursor_key] + 0)
    batch_status = "investigate"

  correctness_status = correctness_failure ? "fail" : "pass"
  if (correctness_status == "fail" || availability_status == "fail" || \
      exact_status == "fail" || pointer_status == "fail" || \
      adversarial_status == "fail" || cursor_status == "fail" || \
      indexed_model_status == "fail")
    recommendation = "stop"
  else if (tight_status == "pass" && directory_status == "pass" && \
           bookkeeping_status == "pass" && locality_status == "pass" && \
           timing_status == "pass")
    recommendation = "continue"
  else
    recommendation = "revise"

  print "gate", "observed", "threshold", "status", "detail" > assessment
  print "correctness_counters", correctness_status,
        "live=0, exact destruction, no copies/pointer failures, late/recovery=1",
        correctness_status, "aggregated across every retained sample" >> assessment
  print "matrix_availability", group_count "/24", "24/24",
        availability_status, "all applicable workload/variant groups" >> assessment
  print "exact_allocator_capacity", exact_status,
        "builder returned/allocator-requested=1 and committed/allocator-requested=1",
        exact_status, "all successful builder rows at both directory bounds" >> assessment
  print "tight_directory_bound", max_tight_used "/" max_tight_required,
        "used<=4 and required<=4", tight_status,
        "maximum builder4 normal-trace used/required entries" >> assessment
  print "adversarial_fallback", directory_used[fragment_key] "/" directory_required[fragment_key],
        "builder32 used=required=5 and builder4 rejected transactionally",
        adversarial_status, "only eight alternating free leaves remain in the 4 GiB arena" >> assessment
  print "cursor_validation_model", cursor_status,
        "one cursor creation and segments-allocations transitions; three lifecycle validations",
        cursor_status, "seal, cursor creation, and release each validate once" >> assessment
  print "indexed_validation_model", indexed_model_status,
        "full validations=indexed lookups+2*allocations", indexed_model_status,
        "defensive lookup cost remains explicit" >> assessment
  print "tight_directory_storage", sprintf("%.6f", directory_ratio), "<1",
        directory_status,
        sprintf("builder4/page-scatter provisioned bytes (%d/%d)", builder_directory, scatter_directory) >> assessment
  print "builder_vs_chain_bookkeeping", sprintf("%.6f", bookkeeping_worst), "<1",
        bookkeeping_status,
        "worst fixed builder+directory / chain<int> bookkeeping on lifecycle/cursor" >> assessment
  print "pointer_and_copy_stability", pointer_status,
        "zero copied bytes, copy/move constructors, and pointer failures",
        pointer_status, "all successful builder rows" >> assessment
  print "fragmented_largest_free", locality_status,
        "builder32 >= raw composite32 and page scatter", locality_status,
        "measured before releasing adversarial blockers" >> assessment
  print "stable_timing_regressions", stable_regressions, "0", timing_status,
        "ratio >1.15 only when both MAD/median values <=3%; missing pairs fail" >> assessment
  print "additional_batch_surface", batch_status, "defer|investigate", "record",
        "one composite acquisition/release already owns multiple segments" >> assessment
  print "preliminary_decision", recommendation, "continue|revise|stop", "record",
        "final interpretation belongs in CDRA-PLANNED-BUILDER-RESULTS.md" >> assessment
}
' "$raw"
