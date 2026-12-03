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
test_samples=${CDRA_EMPTY_TEST_SAMPLES:-0}
ratio_gate=${CDRA_EMPTY_RATIO_GATE:-0.97}
savings_gate=${CDRA_EMPTY_SAVINGS_GATE_NS:-35}
require_actual_savings=${CDRA_EMPTY_REQUIRE_ACTUAL_SAVINGS:-0}

case "$test_samples" in
  *[!0-9]*|'') echo "CDRA_EMPTY_TEST_SAMPLES must be an integer" >&2; exit 2 ;;
esac
case "$ratio_gate" in
  0.97|0.98) ;;
  *) echo "CDRA_EMPTY_RATIO_GATE must be 0.97 or 0.98" >&2; exit 2 ;;
esac
case "$savings_gate" in
  20|35) ;;
  *) echo "CDRA_EMPTY_SAVINGS_GATE_NS must be 20 or 35" >&2; exit 2 ;;
esac
case "$require_actual_savings" in
  0|1) ;;
  *) echo "CDRA_EMPTY_REQUIRE_ACTUAL_SAVINGS must be 0 or 1" >&2; exit 2 ;;
esac
for output in "$summary" "$comparisons" "$assessment"; do
  if [ "$output" = "$raw" ]; then
    echo "analyzer outputs must not overwrite raw input" >&2
    exit 2
  fi
done

awk -F '\t' -v OFS='\t' -v summary="$summary" \
  -v comparisons="$comparisons" -v assessment="$assessment" \
  -v test_samples="$test_samples" -v ratio_gate="$ratio_gate" \
  -v savings_gate="$savings_gate" \
  -v require_actual_savings="$require_actual_savings" '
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
  if (count % 2) return observations[metric_key(metric, group, middle + 1)]
  return (observations[metric_key(metric, group, middle)] + \
          observations[metric_key(metric, group, middle + 1)]) / 2
}
function require_group(workload, scale, variant, group) {
  group = key(workload, scale, variant)
  if (!(group in sample_count)) ++missing_groups
}
function emit_comparison(workload, scale, candidate, baseline,
                         candidate_key, baseline_key, ratio, saved, status) {
  candidate_key = key(workload, scale, candidate)
  baseline_key = key(workload, scale, baseline)
  if (!(candidate_key in median_time) || !(baseline_key in median_time)) return
  ratio = median_time[candidate_key] / median_time[baseline_key]
  saved = median_time[baseline_key] - median_time[candidate_key]
  status = "neutral"
  if (noise[candidate_key] > 3 || noise[baseline_key] > 3)
    status = "noisy"
  else if (ratio <= ratio_gate && saved >= savings_gate)
    status = "eligible"
  else if (ratio > 1.03)
    status = "regression"
  print workload, scale, candidate, baseline,
        sprintf("%.6f", median_time[candidate_key]),
        sprintf("%.6f", median_time[baseline_key]), sprintf("%.6f", ratio),
        sprintf("%.6f", saved), sprintf("%.3f", noise[candidate_key]),
        sprintf("%.3f", noise[baseline_key]), ownership[candidate_key],
        ownership[baseline_key], complete_passes[candidate_key],
        complete_passes[baseline_key], status >> comparisons
}
NR == 1 {
  expected = "pair\tposition\tsample\tschema\tworkload\tscale\tvariant\tvalue_kind\toperations\telapsed_ns\trequested_bytes\tallocated_bytes\tlive_bytes\tpeak_owned_bytes\tmetadata_bytes\tfrontier_bytes\tbookkeeping_bytes\tdirectory_entries\tdirectory_capacity\tdirectory_bytes\tsegments\tplanned_elements\tconstructed_elements\tdestroyed_elements\tcopy_move_constructors\tdestructor_calls\tsaved_pointer_failures\tallocation_calls\trelease_calls\tallocator_plan_attempts\townership_validation_nodes\trelease_parent_nodes\tsplit_operations\tcoalesce_operations\tbuilder_full_token_validations\tcomplete_validation_passes\tvalidation_publications\tstate_resets\tlargest_free_bytes\tlate_large_success\tfull_recovery\tchecksum\ttimer_boundaries"
  if ($0 != expected) {
    print "unexpected CDRA empty-release raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  expected_position = ($1 + 0) % 2 == 1 ? "AB" : "BA"
  if (NF != 43 || $4 != "cdra-builder-empty-release-v1" ||
      $9 + 0 <= 0 || $10 + 0 <= 0 || $43 + 0 <= 0 || $1 + 0 <= 0 ||
      $1 != $3 || $2 != expected_position) {
    print "invalid CDRA empty-release row at line " NR > "/dev/stderr"
    exit 3
  }
  group = key($5, $6, $7)
  identity = group SUBSEP $3
  if (identity in seen_sample) {
    print "duplicate CDRA empty-release sample at line " NR > "/dev/stderr"
    exit 3
  }
  seen_sample[identity] = 1
  signature = $8 SUBSEP $9
  for (field = 11; field <= 43; ++field)
    signature = signature SUBSEP $field
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    workload_of[group] = $5
    scale_of[group] = $6
    variant_of[group] = $7
    kind[group] = $8
    invariant_signature[group] = signature
    operations[group] = $9
    requested[group] = $11
    allocated[group] = $12
    live[group] = $13
    peak[group] = $14
    metadata[group] = $15
    frontier[group] = $16
    bookkeeping[group] = $17
    directory_entries[group] = $18
    directory_capacity[group] = $19
    directory_bytes[group] = $20
    segments[group] = $21
    planned[group] = $22
    constructed[group] = $23
    destroyed[group] = $24
    copies[group] = $25
    destructors[group] = $26
    pointer_failures[group] = $27
    allocations[group] = $28
    releases[group] = $29
    plans[group] = $30
    ownership[group] = $31
    release_parents[group] = $32
    splits[group] = $33
    coalesces[group] = $34
    builder_validations[group] = $35
    complete_passes[group] = $36
    publications[group] = $37
    resets[group] = $38
    largest[group] = $39
    late[group] = $40
    recovery[group] = $41
    checksum[group] = $42
    timer_boundaries[group] = $43
    stable[group] = 1
  } else if (signature != invariant_signature[group]) {
    stable[group] = 0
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
        "requested_bytes", "allocated_bytes", "live_bytes",
        "peak_owned_bytes", "metadata_bytes", "frontier_bytes",
        "bookkeeping_bytes", "directory_entries", "directory_capacity",
        "directory_bytes", "segments", "planned_elements",
        "constructed_elements", "destroyed_elements",
        "copy_move_constructors", "destructor_calls",
        "saved_pointer_failures", "allocation_calls", "release_calls",
        "allocator_plan_attempts", "ownership_validation_nodes",
        "release_parent_nodes", "split_operations", "coalesce_operations",
        "builder_full_token_validations", "complete_validation_passes",
        "validation_publications", "state_resets", "largest_free_bytes",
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

    is_empty = workload_of[group] == "release_empty"
    is_direct_duplicate = variant_of[group] ~ /^direct_duplicate_/
    is_direct_single = variant_of[group] ~ /^direct_single_/
    is_actual_baseline = variant_of[group] ~ /^actual_baseline_/
    is_actual_candidate = variant_of[group] ~ /^actual_candidate_/
    is_live = variant_of[group] ~ /^live_/
    is_raw = variant_of[group] ~ /^raw_/
    is_page = variant_of[group] == "page"
    status = "pass"
    if (!stable[group] || count < 3 || live[group] + 0 != 0 ||
        planned[group] + 0 <= 0 || allocated[group] + 0 <= 0 ||
        peak[group] + 0 <= 0 || allocations[group] != releases[group] ||
        (is_empty && releases[group] != operations[group]) ||
        copies[group] + 0 != 0 ||
        pointer_failures[group] + 0 != 0 || late[group] + 0 != 1 ||
        recovery[group] + 0 != 1 || timer_boundaries[group] + 0 == 0 ||
        (is_empty && (constructed[group] + 0 != 0 || destroyed[group] + 0 != 0 ||
                      destructors[group] + 0 != 0)) ||
        (!is_empty && (!is_live || constructed[group] + 0 == 0 ||
                       destroyed[group] != constructed[group] ||
                       destructors[group] != constructed[group])) ||
        ((is_direct_duplicate || is_direct_single) &&
         (builder_validations[group] != operations[group] ||
          publications[group] != operations[group] ||
          complete_passes[group] != operations[group] * \
              (is_direct_duplicate ? 2 : 1))) ||
        ((is_actual_baseline || is_actual_candidate) &&
         (builder_validations[group] != releases[group] ||
          publications[group] != releases[group] ||
          complete_passes[group] != releases[group] * \
              (is_actual_baseline ? 2 : 1))) ||
        (is_live && (builder_validations[group] != 2 * releases[group] ||
                     publications[group] != builder_validations[group] ||
                     complete_passes[group] != 3 * releases[group])) ||
        (is_raw && (builder_validations[group] + 0 != 0 ||
                    publications[group] + 0 != 0 ||
                    complete_passes[group] != releases[group])) ||
        (is_page && (builder_validations[group] + 0 != 0 ||
                     complete_passes[group] + 0 != 0)))
      status = "fail"
    if (status == "fail") correctness_failure = 1

    print workload_of[group], scale_of[group], variant_of[group], kind[group],
          count, sprintf("%.6f", median_time[group]), sprintf("%.6f", p95),
          sprintf("%.6f", mad), sprintf("%.3f", noise[group]),
          operations[group], requested[group], allocated[group], live[group],
          peak[group], metadata[group], frontier[group], bookkeeping[group],
          directory_entries[group], directory_capacity[group],
          directory_bytes[group], segments[group], planned[group],
          constructed[group], destroyed[group], copies[group],
          destructors[group], pointer_failures[group], allocations[group],
          releases[group], plans[group], ownership[group],
          release_parents[group], splits[group], coalesces[group],
          builder_validations[group], complete_passes[group],
          publications[group], resets[group], largest[group], late[group],
          recovery[group], checksum[group], timer_boundaries[group], status \
          >> summary
  }

  split("small cache standard", scales, " ")
  split("packed frontier", topologies, " ")
  for (s = 1; s <= 3; ++s) {
    for (t = 1; t <= 2; ++t) {
      require_group("release_empty", scales[s],
                    "direct_duplicate_" topologies[t])
      require_group("release_empty", scales[s],
                    "direct_single_" topologies[t])
      require_group("release_empty", scales[s],
                    "actual_baseline_" topologies[t])
      require_group("release_empty", scales[s],
                    "actual_candidate_" topologies[t])
    }
    require_group("release_empty", scales[s], "raw_packed")
    require_group("release_empty", scales[s], "raw_frontier")
    require_group("release_empty", scales[s], "page")
  }
  split("release_full lifecycle", live_workloads, " ")
  for (s = 2; s <= 3; ++s)
    for (w = 1; w <= 2; ++w) {
      require_group(live_workloads[w], scales[s], "live_baseline")
      require_group(live_workloads[w], scales[s], "live_candidate")
    }
  matrix_ok = group_count == 41 && missing_groups == 0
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
        "candidate_per_baseline", "saved_ns_per_op",
        "candidate_noise_percent", "baseline_noise_percent",
        "candidate_ownership_nodes", "baseline_ownership_nodes",
        "candidate_validation_passes", "baseline_validation_passes",
        "timing_status" > comparisons
  for (s = 1; s <= 3; ++s) {
    for (t = 1; t <= 2; ++t) {
      emit_comparison("release_empty", scales[s],
                      "direct_single_" topologies[t],
                      "direct_duplicate_" topologies[t])
      emit_comparison("release_empty", scales[s],
                      "actual_candidate_" topologies[t],
                      "actual_baseline_" topologies[t])
    }
    emit_comparison("release_empty", scales[s],
                    "actual_candidate_packed", "raw_packed")
    emit_comparison("release_empty", scales[s], "raw_packed", "page")
  }
  for (s = 2; s <= 3; ++s)
    for (w = 1; w <= 2; ++w)
      emit_comparison(live_workloads[w], scales[s], "live_candidate",
                      "live_baseline")

  validation_work_ok = 1
  direct_ok = 1
  actual_ok = 1
  live_ok = 1
  decisive_noise_ok = 1
  for (s = 1; s <= 3; ++s) {
    for (t = 1; t <= 2; ++t) {
      single = key("release_empty", scales[s], "direct_single_" topologies[t])
      duplicate = key("release_empty", scales[s], "direct_duplicate_" topologies[t])
      actual_candidate = key("release_empty", scales[s], "actual_candidate_" topologies[t])
      actual_baseline = key("release_empty", scales[s], "actual_baseline_" topologies[t])
      if (2 * ownership[single] != ownership[duplicate] ||
          2 * ownership[actual_candidate] != ownership[actual_baseline])
        validation_work_ok = 0
      if (s >= 2) {
        direct_ratio = median_time[single] / median_time[duplicate]
        direct_saved = median_time[duplicate] - median_time[single]
        actual_ratio = median_time[actual_candidate] / median_time[actual_baseline]
        actual_saved = median_time[actual_baseline] - median_time[actual_candidate]
        if (direct_ratio > ratio_gate || direct_saved < savings_gate)
          direct_ok = 0
        if (actual_ratio > ratio_gate ||
            (require_actual_savings && actual_saved < savings_gate))
          actual_ok = 0
        if (noise[single] > 3 || noise[duplicate] > 3 ||
            noise[actual_candidate] > 3 || noise[actual_baseline] > 3)
          decisive_noise_ok = 0
      }
    }
  }
  for (s = 2; s <= 3; ++s)
    for (w = 1; w <= 2; ++w) {
      candidate = key(live_workloads[w], scales[s], "live_candidate")
      baseline = key(live_workloads[w], scales[s], "live_baseline")
      ratio = median_time[candidate] / median_time[baseline]
      if (ownership[candidate] != ownership[baseline]) validation_work_ok = 0
      if (ratio > 1.03) live_ok = 0
    }
  timing_ok = direct_ok && actual_ok && live_ok && decisive_noise_ok

  print "gate", "status", "detail" > assessment
  print "matrix", matrix_ok ? "pass" : "fail",
        "groups=" group_count ";expected=41;missing=" (missing_groups + 0) ";samples=" expected_samples >> assessment
  print "correctness", correctness_failure ? "fail" : "pass",
        "stable resources, counters, lifetimes, pointer identity, and complete recovery" >> assessment
  print "validation_work", validation_work_ok ? "pass" : "fail",
        "single path traverses ownership once, duplicate path twice, live path unchanged" >> assessment
  print "direct_empty_release", direct_ok ? "eligible" : "below_gate",
        "cache/standard packed+frontier ratio <= " ratio_gate " and saved_ns >= " savings_gate >> assessment
  print "actual_empty_release", actual_ok ? "eligible" : "below_gate",
        "source-frozen cache/standard packed+frontier ratio <= " ratio_gate \
        (require_actual_savings ? " and saved_ns >= " savings_gate : "") >> assessment
  print "live_path", live_ok ? "pass" : "regression",
        "source-frozen full release/lifecycle ratio <= 1.03 with unchanged validation work; noisy non-regressions are neutral" >> assessment
  print "decisive_noise", decisive_noise_ok ? "pass" : "noisy",
        "cache/standard paired MAD <= 3%" >> assessment
  print "empty_release_candidate",
        (timing_ok && validation_work_ok) ? "eligible" : "stop",
        "eligibility still requires cross-geometry correctness/dependency/surface gates" >> assessment

  if (!matrix_ok || correctness_failure || !validation_work_ok) exit 4
}
' "$raw"
