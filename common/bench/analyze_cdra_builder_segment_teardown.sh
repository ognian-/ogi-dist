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
test_samples=${CDRA_SEGMENT_TEST_SAMPLES:-0}
opaque_gate=${CDRA_SEGMENT_OPAQUE_GATE:-0.95}

case "$test_samples" in
  *[!0-9]*|'')
    echo "CDRA_SEGMENT_TEST_SAMPLES must be a non-negative integer" >&2
    exit 2
    ;;
esac
case "$opaque_gate" in
  0.95|0.98) ;;
  *) echo "CDRA_SEGMENT_OPAQUE_GATE must be 0.95 or 0.98" >&2; exit 2 ;;
esac
for output in "$summary" "$comparisons" "$assessment"; do
  if [ "$output" = "$raw" ]; then
    echo "analyzer outputs must not overwrite raw input" >&2
    exit 2
  fi
done

awk -F '\t' -v OFS='\t' -v summary="$summary" \
  -v comparisons="$comparisons" -v assessment="$assessment" \
  -v test_samples="$test_samples" -v opaque_gate="$opaque_gate" '
function key(workload, scale, variant) {
  return workload "|" scale "|" variant
}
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
function require_group(workload, scale, variant, group) {
  group = key(workload, scale, variant)
  if (!(group in sample_count)) ++missing_groups
}
function emit_comparison(workload, scale, candidate, baseline,
                         candidate_key, baseline_key, ratio, status) {
  candidate_key = key(workload, scale, candidate)
  baseline_key = key(workload, scale, baseline)
  if (!(candidate_key in median_time) || !(baseline_key in median_time)) return
  ratio = median_time[candidate_key] / median_time[baseline_key]
  status = "neutral"
  if (noise[candidate_key] > 3 || noise[baseline_key] > 3)
    status = "noisy"
  else if (ratio <= 0.95)
    status = "material_win"
  else if (ratio < 0.97)
    status = "win"
  else if (ratio > 1.05)
    status = "regression"
  print workload, scale, candidate, baseline,
        sprintf("%.6f", median_time[candidate_key]),
        sprintf("%.6f", median_time[baseline_key]), sprintf("%.6f", ratio),
        sprintf("%.3f", noise[candidate_key]),
        sprintf("%.3f", noise[baseline_key]),
        global_decrements[candidate_key], global_decrements[baseline_key],
        global_tests[candidate_key], global_tests[baseline_key], status \
        >> comparisons
}
NR == 1 {
  expected = "pair\tposition\tsample\tschema\tworkload\tscale\tvariant\tvalue_kind\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_bytes\tsegments_returned\tplanned_elements\telements_constructed\tlogical_destroyed_elements\taccounted_elements\tbuilder_constructed_elements\tbuilder_destroyed_elements\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tallocator_plan_attempts\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tbuilder_full_token_validations\tdestruction_segment_visits\tdestruction_element_visits\taccounting_publications\tstate_resets\tcorrupt_rejections\tlargest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\ttimer_boundaries\tglobal_remaining_decrements\tglobal_remaining_tests\treverse_order_failures\tpublication_sequence_failures\topaque_checksum"
  if ($0 != expected) {
    print "unexpected CDRA segment teardown raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  expected_position = ($1 + 0) % 2 == 1 ? "AB" : "BA"
  if (NF != 55 || $4 != "cdra-builder-segment-teardown-v1" ||
      $9 + 0 <= 0 || $10 + 0 <= 0 || $50 + 0 <= 0 || $1 + 0 <= 0 ||
      $1 != $3 || $2 != expected_position) {
    print "invalid CDRA segment teardown row at line " NR > "/dev/stderr"
    exit 3
  }
  group = key($5, $6, $7)
  sample_id = group SUBSEP $3
  if (sample_id in seen_sample) {
    print "duplicate CDRA segment teardown sample at line " NR > "/dev/stderr"
    exit 3
  }
  seen_sample[sample_id] = 1
  signature = $8 SUBSEP $9
  for (field = 11; field <= 55; ++field)
    signature = signature SUBSEP $field
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    workload_of[group] = $5
    scale_of[group] = $6
    variant_of[group] = $7
    value_kind[group] = $8
    invariant_signature[group] = signature
    operations[group] = $9
    requested[group] = $11
    allocator_requested[group] = $12
    returned[group] = $13
    committed[group] = $14
    live[group] = $15
    peak[group] = $16
    metadata[group] = $17
    frontier[group] = $18
    bookkeeping[group] = $19
    directory_used[group] = $20
    directory_capacity[group] = $21
    directory_bytes[group] = $22
    segments[group] = $23
    planned[group] = $24
    elements[group] = $25
    logical_destroyed[group] = $26
    accounted[group] = $27
    builder_constructed[group] = $28
    builder_destroyed[group] = $29
    copies[group] = $30
    destructors[group] = $31
    pointer_failures[group] = $32
    allocations[group] = $33
    releases[group] = $34
    plans[group] = $35
    ownership[group] = $36
    release_parents[group] = $37
    splits[group] = $38
    coalesces[group] = $39
    builder_validations[group] = $40
    segment_visits[group] = $41
    element_visits[group] = $42
    publications[group] = $43
    resets[group] = $44
    corrupt_rejections[group] = $45
    largest[group] = $46
    late[group] = $47
    recovery[group] = $48
    checksum[group] = $49
    timer_boundaries[group] = $50
    global_decrements[group] = $51
    global_tests[group] = $52
    reverse_failures[group] = $53
    publication_failures[group] = $54
    opaque_checksums[group] = $55
    stable_invariants[group] = 1
  } else if (signature != invariant_signature[group]) {
    stable_invariants[group] = 0
  }
  sample_index = ++sample_count[group]
  observations[metric_key("time", group, sample_index)] = ($10 + 0) / ($9 + 0)
}
END {
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }

  print "workload", "scale", "variant", "value_kind", "samples",
        "median_ns_per_operation", "p95_ns_per_operation",
        "mad_ns_per_operation", "noise_percent", "operations",
        "requested_bytes", "allocator_requested_bytes", "returned_bytes",
        "committed_bytes", "live_bytes", "peak_owned_bytes",
        "metadata_bytes", "frontier_bytes", "bookkeeping_bytes",
        "directory_used_entries", "directory_capacity", "directory_bytes",
        "segments_returned", "planned_elements", "elements_constructed",
        "logical_destroyed_elements", "accounted_elements",
        "builder_constructed_elements", "builder_destroyed_elements",
        "copy_move_constructors", "destructor_calls",
        "saved_pointer_failures", "allocation_calls", "release_calls",
        "allocator_plan_attempts", "ownership_validation_nodes",
        "release_parent_nodes", "split_operations", "coalesce_operations",
        "builder_full_token_validations", "destruction_segment_visits",
        "destruction_element_visits", "accounting_publications",
        "state_resets", "corrupt_rejections", "largest_free_bytes",
        "late_large_success", "full_recovery", "checksum",
        "timer_boundaries", "global_remaining_decrements",
        "global_remaining_tests", "reverse_order_failures",
        "publication_sequence_failures", "opaque_checksum", "status" > summary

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
    is_destroy = workload_of[group] == "destroy"
    is_dual = variant_of[group] ~ /^dual_/
    is_local = variant_of[group] ~ /^local_/
    is_builder = variant_of[group] == "builder"
    expects_opaque = value_kind[group] == "opaque"
    if (!stable_invariants[group] || count < 3 || live[group] + 0 != 0 ||
        returned[group] != committed[group] || copies[group] + 0 != 0 ||
        pointer_failures[group] + 0 != 0 || late[group] + 0 != 1 ||
        recovery[group] + 0 != 1 || timer_boundaries[group] + 0 == 0 ||
        destructors[group] != elements[group] ||
        logical_destroyed[group] != elements[group] ||
        accounted[group] != logical_destroyed[group] ||
        reverse_failures[group] + 0 != 0 ||
        publication_failures[group] + 0 != 0 ||
        (is_destroy && (element_visits[group] != operations[group] ||
                        publications[group] != operations[group])) ||
        (is_dual &&
         (global_decrements[group] != operations[group] ||
          global_tests[group] != operations[group] + 2 * segment_visits[group])) ||
        (is_local && (global_decrements[group] + 0 != 0 ||
                      global_tests[group] + 0 != 0)) ||
        (expects_opaque && opaque_checksums[group] + 0 == 0) ||
        (!expects_opaque && opaque_checksums[group] + 0 != 0) ||
        (is_builder && (builder_constructed[group] != elements[group] ||
                        builder_destroyed[group] != logical_destroyed[group])))
      status = "fail"
    if (status == "fail") correctness_failure = 1

    print workload_of[group], scale_of[group], variant_of[group],
          value_kind[group], count, sprintf("%.6f", median_time[group]),
          sprintf("%.6f", p95), sprintf("%.6f", mad),
          sprintf("%.3f", noise[group]), operations[group], requested[group],
          allocator_requested[group], returned[group], committed[group],
          live[group], peak[group], metadata[group], frontier[group],
          bookkeeping[group], directory_used[group], directory_capacity[group],
          directory_bytes[group], segments[group], planned[group],
          elements[group], logical_destroyed[group], accounted[group],
          builder_constructed[group], builder_destroyed[group], copies[group],
          destructors[group], pointer_failures[group], allocations[group],
          releases[group], plans[group], ownership[group],
          release_parents[group], splits[group], coalesces[group],
          builder_validations[group], segment_visits[group],
          element_visits[group], publications[group], resets[group],
          corrupt_rejections[group], largest[group], late[group],
          recovery[group], checksum[group], timer_boundaries[group],
          global_decrements[group], global_tests[group],
          reverse_failures[group], publication_failures[group],
          opaque_checksums[group], status >> summary
  }

  split("small cache standard", scales, " ")
  split("release_partial release_full lifecycle", phases, " ")
  for (s = 1; s <= 3; ++s) {
    require_group("destroy", scales[s], "dual_collapsible")
    require_group("destroy", scales[s], "local_collapsible")
    require_group("destroy", scales[s], "dual_opaque")
    require_group("destroy", scales[s], "local_opaque")
    for (p = 1; p <= 3; ++p) {
      require_group(phases[p], scales[s], "builder")
      require_group(phases[p], scales[s], "raw")
      require_group(phases[p], scales[s], "page")
    }
  }
  matrix_ok = group_count == 39 && missing_groups == 0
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

  print "workload", "scale", "candidate", "baseline",
        "candidate_median_ns_per_op", "baseline_median_ns_per_op",
        "candidate_per_baseline", "candidate_noise_percent",
        "baseline_noise_percent", "candidate_global_decrements",
        "baseline_global_decrements", "candidate_global_tests",
        "baseline_global_tests", "timing_status" > comparisons
  for (s = 1; s <= 3; ++s) {
    emit_comparison("destroy", scales[s], "local_collapsible",
                    "dual_collapsible")
    emit_comparison("destroy", scales[s], "local_opaque", "dual_opaque")
    for (p = 1; p <= 3; ++p) {
      emit_comparison(phases[p], scales[s], "builder", "raw")
      emit_comparison(phases[p], scales[s], "builder", "page")
      emit_comparison(phases[p], scales[s], "raw", "page")
    }
  }

  opaque_ok = 1
  collapsible_ok = 1
  direct_noise_ok = 1
  for (s = 2; s <= 3; ++s) {
    candidate = key("destroy", scales[s], "local_opaque")
    baseline = key("destroy", scales[s], "dual_opaque")
    opaque_ratio[scales[s]] = median_time[candidate] / median_time[baseline]
    if (opaque_ratio[scales[s]] > opaque_gate) opaque_ok = 0
    if (noise[candidate] > 3 || noise[baseline] > 3) direct_noise_ok = 0
    candidate = key("destroy", scales[s], "local_collapsible")
    baseline = key("destroy", scales[s], "dual_collapsible")
    collapsible_ratio[scales[s]] = median_time[candidate] / median_time[baseline]
    if (collapsible_ratio[scales[s]] > 1.03) collapsible_ok = 0
    if (noise[candidate] > 3 || noise[baseline] > 3) direct_noise_ok = 0
  }
  timing_ok = opaque_ok && collapsible_ok && direct_noise_ok

  print "gate", "status", "detail" > assessment
  print "matrix", matrix_ok ? "pass" : "fail",
        "groups=" group_count ";expected=39;missing=" (missing_groups + 0) ";samples=" expected_samples >> assessment
  print "correctness", correctness_failure ? "fail" : "pass",
        "stable resources, exact lifetimes/publications, reverse order, and complete recovery" >> assessment
  print "segment_local_work", correctness_failure ? "fail" : "pass",
        "candidate removes global remaining decrements/tests while preserving per-object publication" >> assessment
  print "opaque_cache", opaque_ratio["cache"] <= opaque_gate ? "eligible" : "below_gate",
        sprintf("candidate_per_dual=%.6f;gate=%.2f", opaque_ratio["cache"], opaque_gate) >> assessment
  print "opaque_standard", opaque_ratio["standard"] <= opaque_gate ? "eligible" : "below_gate",
        sprintf("candidate_per_dual=%.6f;gate=%.2f", opaque_ratio["standard"], opaque_gate) >> assessment
  print "collapsible_no_regression", collapsible_ok ? "pass" : "fail",
        sprintf("cache=%.6f;standard=%.6f;ceiling=1.03", collapsible_ratio["cache"], collapsible_ratio["standard"]) >> assessment
  print "direct_noise", direct_noise_ok ? "pass" : "noisy",
        "cache/standard candidate and baseline MAD must be <=3%" >> assessment
  print "segment_local_candidate", timing_ok ? "eligible" : "stop",
        "eligibility still requires the cross-geometry and source-frozen actual-control gates" >> assessment

  if (!matrix_ok || correctness_failure) exit 4
}
' "$raw"
