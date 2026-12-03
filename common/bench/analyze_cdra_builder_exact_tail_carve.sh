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
test_samples=${CDRA_CARVE_TEST_SAMPLES:-0}
case "$test_samples" in
  *[!0-9]*|'') echo "CDRA_CARVE_TEST_SAMPLES must be an integer" >&2; exit 2 ;;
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
function key(scale, variant) { return scale "|" variant }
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
function require_group(scale, variant, group) {
  group = key(scale, variant)
  if (!(group in sample_count)) ++missing_groups
}
function emit_comparison(scale, topology, kind, candidate, baseline,
                         candidate_key, baseline_key, ratio, difference,
                         status) {
  candidate_key = key(scale, candidate "_" topology)
  baseline_key = key(scale, baseline "_" topology)
  if (!(candidate_key in median_time) || !(baseline_key in median_time)) return
  ratio = median_time[candidate_key] / median_time[baseline_key]
  difference = median_time[candidate_key] - median_time[baseline_key]
  status = "diagnostic"
  if (noise[candidate_key] > 3 || noise[baseline_key] > 3)
    status = "noisy"
  else if (kind == "actual_direct" && ratio <= 1.10 && difference <= 100)
    status = "eligible"
  else if (kind == "actual_rebuild" && ratio <= 0.75 && difference <= -100)
    status = "eligible"
  else if (scale == "cache" || scale == "standard")
    status = "below_gate"
  print scale, topology, kind, candidate "_" topology,
        baseline "_" topology, sprintf("%.6f", median_time[candidate_key]),
        sprintf("%.6f", median_time[baseline_key]), sprintf("%.6f", ratio),
        sprintf("%.6f", difference), sprintf("%.3f", noise[candidate_key]),
        sprintf("%.3f", noise[baseline_key]), status >> comparisons
  if ((scale == "cache" || scale == "standard") && status == "eligible")
    ++eligible_comparisons
}
NR == 1 {
  expected = "pair\tposition\tsample\tschema\tscale\tvariant\toperations\t" \
             "elapsed_ns\tplanned_leaves\ttarget_leaves\tretained_leaves\t" \
             "released_leaves\tplanned_bytes\tretained_bytes\t" \
             "released_bytes\toriginal_segments\tretained_segments\t" \
             "released_segments\tplanned_elements\ttarget_elements\t" \
             "retained_element_capacity\tunused_element_capacity\t" \
             "released_element_capacity\tlive_elements\t" \
             "operation_constructors\toperation_copy_moves\t" \
             "operation_destructors\tretained_pointer_failures\t" \
             "live_value_failures\tallocation_calls\trelease_calls\t" \
             "rebuilds\townership_validation_nodes\trelease_parent_nodes\t" \
             "builder_full_token_validations\tfull_recovery\tchecksum\t" \
             "timer_boundaries"
  if ($0 != expected) {
    print "unexpected CDRA exact-tail-carve raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  expected_position = ($1 + 0) % 2 == 1 ? "AB" : "BA"
  if (NF != 38 || $4 != "cdra-builder-exact-tail-carve-v1" ||
      $1 + 0 <= 0 || $1 != $3 || $2 != expected_position ||
      $7 + 0 <= 0 || $8 + 0 <= 0 || $38 + 0 <= 0) {
    print "invalid CDRA exact-tail-carve row at line " NR > "/dev/stderr"
    exit 3
  }
  group = key($5, $6)
  identity = group SUBSEP $3
  if (identity in seen_sample) {
    print "duplicate CDRA exact-tail-carve sample at line " NR > "/dev/stderr"
    exit 3
  }
  seen_sample[identity] = 1
  signature = $7
  for (field = 9; field <= 38; ++field)
    signature = signature SUBSEP $field
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    scale_of[group] = $5
    variant_of[group] = $6
    invariant_signature[group] = signature
    operations[group] = $7
    planned_leaves[group] = $9
    target_leaves[group] = $10
    retained_leaves[group] = $11
    released_leaves[group] = $12
    planned_bytes[group] = $13
    retained_bytes[group] = $14
    released_bytes[group] = $15
    original_segments[group] = $16
    retained_segments[group] = $17
    released_segments[group] = $18
    planned_elements[group] = $19
    target_elements[group] = $20
    retained_capacity[group] = $21
    unused_capacity[group] = $22
    released_capacity[group] = $23
    live_elements[group] = $24
    constructors[group] = $25
    copies[group] = $26
    destructors[group] = $27
    pointer_failures[group] = $28
    value_failures[group] = $29
    allocations[group] = $30
    releases[group] = $31
    rebuilds[group] = $32
    ownership[group] = $33
    release_parents[group] = $34
    builder_validations[group] = $35
    recovery[group] = $36
    checksum[group] = $37
    timer_boundaries[group] = $38
    stable[group] = 1
  } else if (signature != invariant_signature[group]) {
    stable[group] = 0
  }
  sample_index = ++sample_count[group]
  observations[metric_key("time", group, sample_index)] = ($8 + 0) / ($7 + 0)
}
END {
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }
  print "scale", "variant", "samples", "median_ns_per_operation",
        "p95_ns_per_operation", "mad_ns_per_operation", "noise_percent",
        "operations", "planned_leaves", "target_leaves", "retained_leaves",
        "released_leaves", "planned_bytes", "retained_bytes",
        "released_bytes", "original_segments", "retained_segments",
        "released_segments", "planned_elements", "target_elements",
        "retained_element_capacity", "unused_element_capacity",
        "released_element_capacity", "live_elements",
        "operation_constructors", "operation_copy_moves",
        "operation_destructors", "retained_pointer_failures",
        "live_value_failures", "allocation_calls", "release_calls",
        "rebuilds", "ownership_validation_nodes", "release_parent_nodes",
        "builder_full_token_validations", "full_recovery", "checksum",
        "timer_boundaries", "status" > summary
  print "scale", "topology", "comparison", "candidate", "baseline",
        "candidate_ns", "baseline_ns", "ratio", "difference_ns",
        "candidate_noise_percent", "baseline_noise_percent", "status" \
        > comparisons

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

    variant = variant_of[group]
    is_hold = variant ~ /^hold_/
    is_whole = variant ~ /^whole_/
    is_rebuild = variant ~ /^rebuild_/
    is_actual = variant ~ /^actual_/
    is_direct = variant ~ /^direct_/
    expected_samples = test_samples != 0 ? test_samples : 15
    status = "pass"
    if (!stable[group] || count < expected_samples ||
        (test_samples != 0 && count != test_samples) ||
        planned_leaves[group] != retained_leaves[group] + released_leaves[group] ||
        planned_bytes[group] != planned_leaves[group] * (planned_bytes[group] / planned_leaves[group]) ||
        retained_bytes[group] * planned_leaves[group] != \
            planned_bytes[group] * retained_leaves[group] ||
        released_bytes[group] * planned_leaves[group] != \
            planned_bytes[group] * released_leaves[group] ||
        retained_capacity[group] < target_elements[group] ||
        unused_capacity[group] != retained_capacity[group] - \
            ((is_hold || is_whole) ? planned_elements[group] : \
                                      target_elements[group]) ||
        live_elements[group] + 0 != 17 || copies[group] + 0 != 0 ||
        value_failures[group] + 0 != 0 || allocations[group] != releases[group] ||
        recovery[group] + 0 != 1 || timer_boundaries[group] != operations[group] * 2 ||
        original_segments[group] + 0 <= 0 || retained_segments[group] + 0 <= 0 ||
        (is_hold && (retained_leaves[group] != planned_leaves[group] ||
                     released_leaves[group] + 0 != 0 ||
                     retained_segments[group] != original_segments[group] ||
                     released_segments[group] + 0 != 0 ||
                     constructors[group] + 0 != 0 || destructors[group] + 0 != 0 ||
                     pointer_failures[group] + 0 != 0 || rebuilds[group] + 0 != 0 ||
                     ownership[group] + 0 != 0 || release_parents[group] + 0 != 0 ||
                     builder_validations[group] + 0 != 0)) ||
        (is_whole && (retained_leaves[group] != planned_leaves[group] ||
                      released_leaves[group] + 0 != 0 ||
                      retained_segments[group] != original_segments[group] ||
                      released_segments[group] + 0 != 0 ||
                      constructors[group] + 0 != 0 || destructors[group] + 0 != 0 ||
                      pointer_failures[group] + 0 != 0 || rebuilds[group] + 0 != 0 ||
                      ownership[group] + 0 == 0 || release_parents[group] + 0 != 0 ||
                      builder_validations[group] + 0 != 0)) ||
        ((!is_hold && !is_whole) &&
         (retained_leaves[group] != target_leaves[group] ||
          released_leaves[group] + 0 == 0 || retained_segments[group] != 2 ||
          released_capacity[group] != released_leaves[group] * \
              (planned_elements[group] / planned_leaves[group]))) ||
        ((is_actual || is_direct) &&
         (constructors[group] + 0 != 0 || destructors[group] + 0 != 0 ||
          pointer_failures[group] + 0 != 0 || rebuilds[group] + 0 != 0 ||
          original_segments[group] != 1 || released_segments[group] + 0 != 0 ||
          ownership[group] + 0 == 0 ||
          builder_validations[group] != (is_actual ? operations[group] : 0))) ||
        (is_rebuild &&
         (constructors[group] != operations[group] * live_elements[group] ||
          destructors[group] != operations[group] * live_elements[group] ||
          rebuilds[group] != operations[group] || ownership[group] + 0 == 0 ||
          release_parents[group] + 0 == 0 || original_segments[group] != 1 ||
          released_segments[group] != 1 ||
          builder_validations[group] != operations[group])) ||
        (!is_hold && !is_whole && !is_rebuild && !is_actual && !is_direct) ||
        (scale_of[group] == "small" &&
         (planned_leaves[group] != 8 || target_leaves[group] != 5)) ||
        (scale_of[group] == "cache" &&
         (planned_leaves[group] != 128 || target_leaves[group] != 65)) ||
        (scale_of[group] == "standard" &&
         (planned_leaves[group] != 1024 || target_leaves[group] != 513)))
      status = "fail"
    if (status == "fail") correctness_failure = 1
    print scale_of[group], variant, count,
          sprintf("%.6f", median_time[group]), sprintf("%.6f", p95),
          sprintf("%.6f", mad), sprintf("%.3f", noise[group]),
          operations[group], planned_leaves[group], target_leaves[group],
          retained_leaves[group], released_leaves[group], planned_bytes[group],
          retained_bytes[group], released_bytes[group], original_segments[group],
          retained_segments[group], released_segments[group], planned_elements[group],
          target_elements[group], retained_capacity[group], unused_capacity[group],
          released_capacity[group], live_elements[group], constructors[group],
          copies[group], destructors[group], pointer_failures[group],
          value_failures[group], allocations[group], releases[group],
          rebuilds[group], ownership[group], release_parents[group],
          builder_validations[group], recovery[group], checksum[group],
          timer_boundaries[group], status >> summary
  }

  split("small cache standard", scales, " ")
  split("packed frontier", topologies, " ")
  split("actual direct whole hold rebuild", variants, " ")
  for (s = 1; s <= 3; ++s)
    for (t = 1; t <= 2; ++t)
      for (v = 1; v <= 5; ++v)
        require_group(scales[s], variants[v] "_" topologies[t])

  for (s = 1; s <= 3; ++s) {
    for (t = 1; t <= 2; ++t) {
      topology = topologies[t]
      actual_key = key(scales[s], "actual_" topology)
      direct_key = key(scales[s], "direct_" topology)
      whole_key = key(scales[s], "whole_" topology)
      hold_key = key(scales[s], "hold_" topology)
      rebuild_key = key(scales[s], "rebuild_" topology)
      if (actual_key in ownership && direct_key in ownership) {
        if (ownership[actual_key] != ownership[direct_key] ||
            release_parents[actual_key] != release_parents[direct_key])
          parity_failure = 1
        if (((scales[s] == "cache" || scales[s] == "standard") &&
             released_bytes[actual_key] * 100 < \
                 planned_bytes[actual_key] * 49) ||
            released_bytes[direct_key] != released_bytes[actual_key] ||
            retained_bytes[direct_key] != retained_bytes[actual_key])
          reclamation_failure = 1
      }
      if (hold_key in released_bytes && released_bytes[hold_key] + 0 != 0)
        reclamation_failure = 1
      if (whole_key in released_bytes && released_bytes[whole_key] + 0 != 0)
        reclamation_failure = 1
      if (rebuild_key in released_bytes && actual_key in released_bytes &&
          released_bytes[rebuild_key] != released_bytes[actual_key])
        reclamation_failure = 1
      emit_comparison(scales[s], topology, "actual_direct", "actual", "direct")
      emit_comparison(scales[s], topology, "actual_rebuild", "actual", "rebuild")
    }
  }

  print "gate", "status", "detail" > assessment
  matrix_status = missing_groups == 0 && group_count == 30 ? "pass" : "fail"
  correctness_status = !correctness_failure ? "pass" : "fail"
  parity_status = !parity_failure ? "pass" : "fail"
  reclamation_status = !reclamation_failure ? "pass" : "fail"
  timing_status = eligible_comparisons == 8 ? "pass" : "below_gate"
  campaign_status = matrix_status == "pass" && correctness_status == "pass" &&
                    parity_status == "pass" && reclamation_status == "pass" &&
                    timing_status == "pass" ? "eligible" : "stop"
  print "matrix", matrix_status, group_count "/30 groups" >> assessment
  print "correctness", correctness_status,
        correctness_failure ? "invariant failure" : "all rows stable" >> assessment
  print "direct_parity", parity_status,
        parity_failure ? "work differs" : "ownership/release work exact" >> assessment
  print "reclamation", reclamation_status,
        reclamation_failure ? "byte gate missed" : \
            "exact suffix; whole/hold zero" >> assessment
  print "timing", timing_status,
        (eligible_comparisons + 0) "/8 decisive comparisons" >> assessment
  print "campaign", campaign_status, "precommitted retain gate" >> assessment
  if (missing_groups || group_count != 30 || correctness_failure ||
      parity_failure || reclamation_failure)
    exit 3
}
' "$raw"
