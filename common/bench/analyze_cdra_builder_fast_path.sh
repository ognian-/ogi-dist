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
test_samples=${CDRA_FAST_TEST_SAMPLES:-0}
case "$test_samples" in
  *[!0-9]*|'') echo "CDRA_FAST_TEST_SAMPLES must be a non-negative integer" >&2; exit 2 ;;
esac

for output in "$summary" "$comparisons" "$assessment"; do
  if [ "$output" = "$raw" ]; then
    echo "analyzer outputs must not overwrite raw input" >&2
    exit 2
  fi
done

awk -F '\t' -v OFS='\t' -v summary="$summary" \
  -v comparisons="$comparisons" -v assessment="$assessment" \
  -v test_samples="$test_samples" '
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
function emit_comparison(workload, candidate, baseline,
                         candidate_key, baseline_key, ratio, status) {
  candidate_key = key(workload, candidate)
  baseline_key = key(workload, baseline)
  if (!(candidate_key in median_time) || !(baseline_key in median_time)) return
  ratio = median_time[candidate_key] / median_time[baseline_key]
  status = "neutral"
  if (noise[candidate_key] > 3 || noise[baseline_key] > 3)
    status = "noisy"
  else if (ratio <= 0.85)
    status = "material_win"
  else if (ratio > 1.10)
    status = "regression"
  print workload, candidate, baseline,
        sprintf("%.6f", median_time[candidate_key]),
        sprintf("%.6f", median_time[baseline_key]), sprintf("%.6f", ratio),
        sprintf("%.3f", noise[candidate_key]),
        sprintf("%.3f", noise[baseline_key]), plans[candidate_key],
        plans[baseline_key], ownership[candidate_key],
        ownership[baseline_key], builder_validations[candidate_key],
        builder_validations[baseline_key], status >> comparisons
}
function require_group(workload, variant, group) {
  group = key(workload, variant)
  if (!(group in sample_count)) ++missing_groups
}
NR == 1 {
  expected = "pair\tposition\tsample\tschema\tworkload\tvariant\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_provisioned_bytes\tsegments_returned\telements_constructed\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tallocator_plan_attempts\tenvelope_visited_nodes\tfallback_visited_nodes\tclaim_preflight_nodes\tclaim_commit_nodes\trelease_parent_nodes\townership_validation_nodes\tsplit_operations\tcoalesce_operations\tlargest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\tbuilder_plan_attempts\tbuilder_plan_successes\tconstruction_chunk_queries\tconstruction_commits\tbuilder_full_token_validations\tbuilder_cursor_creations\tbuilder_cursor_transitions\tbuilder_segment_inspections\tcoordinate_materializations\tfirst_touch_bytes\ttimer_boundaries"
  if ($0 != expected) {
    print "unexpected CDRA builder fast-path raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  expected_position = ($1 + 0) % 2 == 1 ? "AB" : "BA"
  if (NF != 51 || $4 != "cdra-builder-fast-v1" || $7 + 0 <= 0 ||
      $8 + 0 <= 0 || $51 + 0 <= 0 || $1 + 0 <= 0 || $1 != $3 ||
      $2 != expected_position) {
    print "invalid CDRA builder fast-path row at line " NR > "/dev/stderr"
    exit 3
  }
  group = key($5, $6)
  sample_id = group SUBSEP $3
  if (sample_id in seen_sample) {
    print "duplicate CDRA builder fast-path sample at line " NR > "/dev/stderr"
    exit 3
  }
  seen_sample[sample_id] = 1
  signature = $7
  for (field = 9; field <= 51; ++field) {
    if ($6 == "page" && field == 40) continue
    signature = signature SUBSEP $field
  }
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    workload_of[group] = $5
    variant_of[group] = $6
    invariant_signature[group] = signature
    operations[group] = $7
    requested[group] = $9
    allocator_requested[group] = $10
    returned[group] = $11
    committed[group] = $12
    live[group] = $13
    peak[group] = $14
    metadata[group] = $15
    frontier[group] = $16
    bookkeeping[group] = $17
    directory_used[group] = $18
    directory_capacity[group] = $19
    directory_bytes[group] = $20
    segments[group] = $21
    elements[group] = $22
    copies[group] = $23
    destructors[group] = $24
    pointer_failures[group] = $25
    allocations[group] = $26
    releases[group] = $27
    plans[group] = $28
    envelope[group] = $29
    fallback[group] = $30
    claim_preflight[group] = $31
    claim_commit[group] = $32
    release_parent[group] = $33
    ownership[group] = $34
    splits[group] = $35
    coalesces[group] = $36
    largest[group] = $37
    late[group] = $38
    recovery[group] = $39
    checksum[group] = $40
    builder_plans[group] = $41
    builder_successes[group] = $42
    chunk_queries[group] = $43
    commits[group] = $44
    builder_validations[group] = $45
    cursor_creations[group] = $46
    cursor_transitions[group] = $47
    segment_inspections[group] = $48
    materializations[group] = $49
    touch_bytes[group] = $50
    timer_boundaries[group] = $51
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
        "operations", "requested_bytes", "allocator_requested_bytes",
        "returned_bytes", "committed_bytes", "live_bytes",
        "peak_owned_bytes", "metadata_bytes", "frontier_bytes",
        "bookkeeping_bytes", "directory_used_entries", "directory_capacity",
        "directory_provisioned_bytes", "segments_returned",
        "elements_constructed", "copy_move_constructors", "destructor_calls",
        "saved_pointer_failures", "allocation_calls", "release_calls",
        "allocator_plan_attempts", "envelope_visited_nodes",
        "fallback_visited_nodes", "claim_preflight_nodes",
        "claim_commit_nodes", "release_parent_nodes",
        "ownership_validation_nodes", "split_operations",
        "coalesce_operations", "largest_free_bytes", "late_large_success",
        "full_recovery", "checksum", "builder_plan_attempts",
        "builder_plan_successes", "construction_chunk_queries",
        "construction_commits", "builder_full_token_validations",
        "builder_cursor_creations", "builder_cursor_transitions",
        "builder_segment_inspections", "coordinate_materializations",
        "first_touch_bytes", "timer_boundaries", "status" > summary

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
    if (!stable_invariants[group] || count < 3 || live[group] + 0 != 0 ||
        returned[group] != committed[group] || copies[group] + 0 != 0 ||
        pointer_failures[group] + 0 != 0 ||
        destructors[group] != elements[group] || late[group] + 0 != 1 ||
        recovery[group] + 0 != 1 || timer_boundaries[group] + 0 == 0)
      status = "fail"
    if (status == "fail") correctness_failure = 1
    print workload_of[group], variant_of[group], count,
          sprintf("%.6f", median_time[group]), sprintf("%.6f", p95),
          sprintf("%.6f", mad), sprintf("%.3f", noise[group]),
          operations[group], requested[group], allocator_requested[group],
          returned[group], committed[group], live[group], peak[group],
          metadata[group], frontier[group], bookkeeping[group],
          directory_used[group], directory_capacity[group],
          directory_bytes[group], segments[group], elements[group],
          copies[group], destructors[group], pointer_failures[group],
          allocations[group], releases[group], plans[group], envelope[group],
          fallback[group], claim_preflight[group], claim_commit[group],
          release_parent[group], ownership[group], splits[group],
          coalesces[group], largest[group], late[group], recovery[group],
          checksum[group], builder_plans[group], builder_successes[group],
          chunk_queries[group], commits[group], builder_validations[group],
          cursor_creations[group], cursor_transitions[group],
          segment_inspections[group], materializations[group],
          touch_bytes[group], timer_boundaries[group], status >> summary
  }

  variants[1] = "builder_packed"
  variants[2] = "legacy_packed"
  variants[3] = "builder_frontier"
  variants[4] = "legacy_frontier"
  variants[5] = "raw_packed"
  variants[6] = "raw_frontier"
  variants[7] = "page"
  all_workloads[1] = "acquire"
  all_workloads[2] = "fragmented_acquire"
  all_workloads[3] = "release_empty"
  all_workloads[4] = "lifecycle"
  all_workloads[5] = "cursor_lifecycle"
  require_group("layout", "builder_packed")
  require_group("segment_query", "builder_packed")
  require_group("segment_query", "builder_frontier")
  for (w = 1; w <= 5; ++w)
    for (v = 1; v <= 7; ++v) require_group(all_workloads[w], variants[v])
  common_workloads[1] = "coordinate_materialize"
  common_workloads[2] = "ownership_validate"
  common_workloads[3] = "construct_cold"
  common_workloads[4] = "construct_warm"
  common_workloads[5] = "cursor_create"
  common_workloads[6] = "cursor_traverse"
  common_workloads[7] = "release_constructed"
  common_workloads[8] = "first_touch"
  common_variants[1] = "builder_packed"
  common_variants[2] = "builder_frontier"
  common_variants[3] = "raw_packed"
  common_variants[4] = "raw_frontier"
  common_variants[5] = "page"
  for (w = 1; w <= 8; ++w)
    for (v = 1; v <= 5; ++v)
      require_group(common_workloads[w], common_variants[v])
  require_group("reverse_destroy", "raw_packed")
  require_group("reverse_destroy", "raw_frontier")
  require_group("reverse_destroy", "page")
  require_group("construction_state", "builder_packed")
  require_group("construction_state", "builder_frontier")
  require_group("seal", "builder_packed")
  require_group("seal", "builder_frontier")

  matrix_ok = group_count == 85 && missing_groups == 0
  expected_samples = 0
  for (group_index = 1; group_index <= group_count; ++group_index) {
    count = sample_count[groups[group_index]]
    if (expected_samples == 0) expected_samples = count
    if (count != expected_samples) matrix_ok = 0
    if (test_samples != 0) {
      if (count != test_samples) matrix_ok = 0
    } else if (count != 15 && count != 30) {
      matrix_ok = 0
    }
  }

  print "workload", "candidate", "baseline",
        "candidate_median_ns_per_op", "baseline_median_ns_per_op",
        "candidate_per_baseline", "candidate_noise_percent",
        "baseline_noise_percent", "candidate_allocator_plan_attempts",
        "baseline_allocator_plan_attempts",
        "candidate_ownership_validation_nodes",
        "baseline_ownership_validation_nodes",
        "candidate_builder_full_token_validations",
        "baseline_builder_full_token_validations", "timing_status" > comparisons

  for (w = 1; w <= 5; ++w) {
    emit_comparison(all_workloads[w], "builder_packed", "legacy_packed")
    emit_comparison(all_workloads[w], "builder_frontier", "legacy_frontier")
  }
  for (w = 1; w <= 8; ++w) {
    emit_comparison(common_workloads[w], "builder_frontier", "builder_packed")
    emit_comparison(common_workloads[w], "raw_frontier", "raw_packed")
    emit_comparison(common_workloads[w], "builder_packed", "raw_packed")
    emit_comparison(common_workloads[w], "builder_packed", "page")
    emit_comparison(common_workloads[w], "raw_packed", "page")
  }
  for (w = 1; w <= 5; ++w) {
    emit_comparison(all_workloads[w], "builder_frontier", "builder_packed")
    emit_comparison(all_workloads[w], "raw_frontier", "raw_packed")
    emit_comparison(all_workloads[w], "builder_packed", "raw_packed")
    emit_comparison(all_workloads[w], "builder_packed", "page")
  }
  emit_comparison("segment_query", "builder_frontier", "builder_packed")
  emit_comparison("construction_state", "builder_frontier", "builder_packed")
  emit_comparison("seal", "builder_frontier", "builder_packed")
  emit_comparison("reverse_destroy", "raw_frontier", "raw_packed")
  emit_comparison("reverse_destroy", "raw_packed", "page")

  fixed_packed = key("lifecycle", "builder_packed")
  legacy_packed = key("lifecycle", "legacy_packed")
  fixed_frontier = key("lifecycle", "builder_frontier")
  legacy_frontier = key("lifecycle", "legacy_frontier")
  one_plan_ok = plans[fixed_packed] == allocations[fixed_packed] &&
                plans[legacy_packed] == 2 * allocations[legacy_packed] &&
                plans[fixed_frontier] == allocations[fixed_frontier] &&
                plans[legacy_frontier] == 2 * allocations[legacy_frontier]
  packed_cycle_ns = median_time[fixed_packed] * operations[fixed_packed] / \
                    allocations[fixed_packed]
  frontier_cycle_ns = median_time[fixed_frontier] * operations[fixed_frontier] / \
                      allocations[fixed_frontier]
  packed_coordinate_fraction = \
      median_time[key("coordinate_materialize", "builder_packed")] * 10 / \
      packed_cycle_ns
  frontier_coordinate_fraction = \
      median_time[key("coordinate_materialize", "builder_frontier")] * 10 / \
      frontier_cycle_ns
  packed_validation_fraction = \
      median_time[key("ownership_validate", "builder_packed")] * 3 / \
      packed_cycle_ns
  frontier_validation_fraction = \
      median_time[key("ownership_validate", "builder_frontier")] * 3 / \
      frontier_cycle_ns
  lease_gate = (packed_coordinate_fraction >= 0.15 &&
                frontier_coordinate_fraction >= 0.15) ||
               (packed_validation_fraction >= 0.15 &&
                frontier_validation_fraction >= 0.15)

  print "gate", "status", "detail" > assessment
  print "matrix", matrix_ok ? "pass" : "fail",
        "groups=" group_count ";expected=85;missing=" missing_groups ";samples=" expected_samples >> assessment
  print "correctness", correctness_failure ? "fail" : "pass",
        "stable resources, lifetimes, recovery, and sample invariants" >> assessment
  print "single_plan", one_plan_ok ? "pass" : "fail",
        "fixed packed/frontier use one plan per lifecycle; controls use two" >> assessment
  print "coordinate_fraction_packed", packed_coordinate_fraction >= 0.15 ? "eligible" : "below_gate",
        sprintf("estimated_fraction=%.6f;gate=0.15;ten arithmetic materializations", packed_coordinate_fraction) >> assessment
  print "coordinate_fraction_frontier", frontier_coordinate_fraction >= 0.15 ? "eligible" : "below_gate",
        sprintf("estimated_fraction=%.6f;gate=0.15;ten arithmetic materializations", frontier_coordinate_fraction) >> assessment
  print "validation_fraction_packed", packed_validation_fraction >= 0.15 ? "eligible" : "below_gate",
        sprintf("estimated_fraction=%.6f;gate=0.15;three complete validations", packed_validation_fraction) >> assessment
  print "validation_fraction_frontier", frontier_validation_fraction >= 0.15 ? "eligible" : "below_gate",
        sprintf("estimated_fraction=%.6f;gate=0.15;three complete validations", frontier_validation_fraction) >> assessment
  print "lease_evidence", lease_gate ? "eligible" : "stop",
        "candidate requires the same retained 15% component gate in packed and frontier paths" >> assessment

  if (!matrix_ok || correctness_failure || !one_plan_ok) exit 4
}
' "$raw"
