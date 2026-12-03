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
test_samples=${CDRA_TEARDOWN_TEST_SAMPLES:-0}
case "$test_samples" in
  *[!0-9]*|'')
    echo "CDRA_TEARDOWN_TEST_SAMPLES must be a non-negative integer" >&2
    exit 2
    ;;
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
  else if (ratio <= 0.85)
    status = "material_win"
  else if (ratio > 1.10)
    status = "regression"
  print workload, scale, candidate, baseline,
        sprintf("%.6f", median_time[candidate_key]),
        sprintf("%.6f", median_time[baseline_key]), sprintf("%.6f", ratio),
        sprintf("%.3f", noise[candidate_key]),
        sprintf("%.3f", noise[baseline_key]),
        element_visits[candidate_key], element_visits[baseline_key],
        publications[candidate_key], publications[baseline_key], status \
        >> comparisons
}
NR == 1 {
  expected = "pair\tposition\tsample\tschema\tworkload\tscale\tvariant\tvalue_kind\toperations\telapsed_ns\trequested_bytes\tallocator_requested_bytes\treturned_bytes\tcommitted_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_used_entries\tdirectory_capacity\tdirectory_bytes\tsegments_returned\tplanned_elements\telements_constructed\tlogical_destroyed_elements\taccounted_elements\tbuilder_constructed_elements\tbuilder_destroyed_elements\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tallocator_plan_attempts\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tbuilder_full_token_validations\tdestruction_segment_visits\tdestruction_element_visits\taccounting_publications\tstate_resets\tcorrupt_rejections\tlargest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\ttimer_boundaries"
  if ($0 != expected) {
    print "unexpected CDRA builder teardown raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  expected_position = ($1 + 0) % 2 == 1 ? "AB" : "BA"
  if (NF != 50 || $4 != "cdra-builder-teardown-v1" || $9 + 0 <= 0 ||
      $10 + 0 <= 0 || $50 + 0 <= 0 || $1 + 0 <= 0 || $1 != $3 ||
      $2 != expected_position) {
    print "invalid CDRA builder teardown row at line " NR > "/dev/stderr"
    exit 3
  }
  group = key($5, $6, $7)
  sample_id = group SUBSEP $3
  if (sample_id in seen_sample) {
    print "duplicate CDRA builder teardown sample at line " NR > "/dev/stderr"
    exit 3
  }
  seen_sample[sample_id] = 1
  signature = $8 SUBSEP $9
  for (field = 11; field <= 50; ++field)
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
        "timer_boundaries", "status" > summary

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
    is_account = workload_of[group] == "account_trivial" ||
                 workload_of[group] == "account_nontrivial"
    expects_destructor = value_kind[group] == "nontrivial" && !is_account
    is_builder = variant_of[group] == "builder_packed" ||
                 variant_of[group] == "builder_frontier" ||
                 variant_of[group] == "builder_trivial_packed" ||
                 variant_of[group] == "builder_trivial_frontier" ||
                 variant_of[group] == "builder_nontrivial_packed"
    if (!stable_invariants[group] || count < 3 || live[group] + 0 != 0 ||
        returned[group] != committed[group] || copies[group] + 0 != 0 ||
        pointer_failures[group] + 0 != 0 || late[group] + 0 != 1 ||
        recovery[group] + 0 != 1 || timer_boundaries[group] + 0 == 0 ||
        (expects_destructor && destructors[group] != elements[group]) ||
        (!expects_destructor && destructors[group] + 0 != 0) ||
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
          recovery[group], checksum[group], timer_boundaries[group], status \
          >> summary
  }

  split("small cache standard", scales, " ")
  split("destroy_trivial destroy_nontrivial account_trivial account_nontrivial",
        kernel_workloads, " ")
  for (s = 1; s <= 3; ++s) {
    for (w = 1; w <= 4; ++w) {
      require_group(kernel_workloads[w], scales[s], "legacy_kernel")
      require_group(kernel_workloads[w], scales[s], "candidate_kernel")
    }
    require_group("validate", scales[s], "builder_packed")
    require_group("validate", scales[s], "builder_frontier")
    require_group("allocator_release", scales[s], "raw_packed")
    require_group("allocator_release", scales[s], "raw_frontier")
    require_group("allocator_release", scales[s], "page")
    for (w = 1; w <= 3; ++w) {
      phase = w == 1 ? "release_partial" :
              (w == 2 ? "release_full" : "lifecycle")
      require_group(phase, scales[s], "builder_trivial_packed")
      require_group(phase, scales[s], "builder_nontrivial_packed")
      require_group(phase, scales[s], "raw_packed")
      require_group(phase, scales[s], "page")
    }
  }
  require_group("release_empty", "standard", "builder_trivial_packed")
  require_group("release_empty", "standard", "builder_trivial_frontier")
  require_group("release_empty", "standard", "raw_packed")
  require_group("release_empty", "standard", "raw_frontier")
  require_group("release_empty", "standard", "page")
  require_group("builder_reset", "none", "builder_trivial_packed")

  matrix_ok = group_count == 81 && missing_groups == 0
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
        "baseline_noise_percent", "candidate_element_visits",
        "baseline_element_visits", "candidate_accounting_publications",
        "baseline_accounting_publications", "timing_status" > comparisons
  for (s = 1; s <= 3; ++s) {
    for (w = 1; w <= 4; ++w)
      emit_comparison(kernel_workloads[w], scales[s], "candidate_kernel",
                      "legacy_kernel")
    emit_comparison("validate", scales[s], "builder_frontier",
                    "builder_packed")
    emit_comparison("allocator_release", scales[s], "raw_frontier",
                    "raw_packed")
    emit_comparison("allocator_release", scales[s], "raw_packed", "page")
    for (w = 1; w <= 3; ++w) {
      phase = w == 1 ? "release_partial" :
              (w == 2 ? "release_full" : "lifecycle")
      emit_comparison(phase, scales[s], "builder_nontrivial_packed",
                      "raw_packed")
      emit_comparison(phase, scales[s], "builder_trivial_packed",
                      "raw_packed")
      emit_comparison(phase, scales[s], "builder_trivial_packed", "page")
      emit_comparison(phase, scales[s], "raw_packed", "page")
    }
  }
  emit_comparison("release_empty", "standard", "builder_trivial_packed",
                  "raw_packed")
  emit_comparison("release_empty", "standard", "builder_trivial_frontier",
                  "raw_frontier")
  emit_comparison("release_empty", "standard", "raw_packed", "page")

  trivial_work_ok = 1
  nontrivial_publication_ok = 1
  for (s = 1; s <= 3; ++s) {
    direct = key("destroy_trivial", scales[s], "candidate_kernel")
    if (element_visits[direct] + 0 != 0 || segment_visits[direct] + 0 != 0 ||
        accounted[direct] != operations[direct] ||
        publications[direct] >= operations[direct])
      trivial_work_ok = 0
    for (w = 1; w <= 3; ++w) {
      phase = w == 1 ? "release_partial" :
              (w == 2 ? "release_full" : "lifecycle")
      trivial = key(phase, scales[s], "builder_trivial_packed")
      nontrivial = key(phase, scales[s], "builder_nontrivial_packed")
      if (element_visits[trivial] + 0 != 0 ||
          builder_destroyed[trivial] != logical_destroyed[trivial] ||
          (logical_destroyed[trivial] + 0 != 0 &&
           publications[trivial] != releases[trivial]))
        trivial_work_ok = 0
      if (publications[nontrivial] != logical_destroyed[nontrivial])
        nontrivial_publication_ok = 0
    }
  }

  cache_legacy = key("destroy_nontrivial", "cache", "legacy_kernel")
  cache_candidate = key("destroy_nontrivial", "cache", "candidate_kernel")
  standard_legacy = key("destroy_nontrivial", "standard", "legacy_kernel")
  standard_candidate = key("destroy_nontrivial", "standard", "candidate_kernel")
  cache_ratio = median_time[cache_candidate] / median_time[cache_legacy]
  standard_ratio = median_time[standard_candidate] / median_time[standard_legacy]
  cache_gate = cache_ratio <= 0.85 && noise[cache_candidate] <= 3 &&
               noise[cache_legacy] <= 3
  standard_gate = standard_ratio <= 0.85 && noise[standard_candidate] <= 3 &&
                  noise[standard_legacy] <= 3
  nontrivial_gate = cache_gate && standard_gate

  print "gate", "status", "detail" > assessment
  print "matrix", matrix_ok ? "pass" : "fail",
        "groups=" group_count ";expected=81;missing=" (missing_groups + 0) ";samples=" expected_samples >> assessment
  print "correctness", correctness_failure ? "fail" : "pass",
        "stable resources, counters, lifetimes, and complete recovery" >> assessment
  print "trivial_constant_work", trivial_work_ok ? "pass" : "fail",
        "candidate and production builder publish once with zero segment/element visits" >> assessment
  print "nontrivial_publication", nontrivial_publication_ok ? "preserved" : "fail",
        "retained builder publishes destroyed count after every destructor" >> assessment
  print "nontrivial_cache", cache_gate ? "eligible" : "below_gate",
        sprintf("candidate_per_legacy=%.6f;gate=0.85;candidate_noise=%.3f;legacy_noise=%.3f",
                cache_ratio, noise[cache_candidate], noise[cache_legacy]) >> assessment
  print "nontrivial_standard", standard_gate ? "eligible" : "below_gate",
        sprintf("candidate_per_legacy=%.6f;gate=0.85;candidate_noise=%.3f;legacy_noise=%.3f",
                standard_ratio, noise[standard_candidate], noise[standard_legacy]) >> assessment
  print "nontrivial_candidate", nontrivial_gate ? "eligible" : "stop",
        "requires a stable >=15% direct win at cache and standard scales in both geometries" >> assessment

  if (!matrix_ok || correctness_failure || !trivial_work_ok ||
      !nontrivial_publication_ok)
    exit 4
}
' "$raw"
