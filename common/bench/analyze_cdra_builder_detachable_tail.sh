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
test_samples=${CDRA_DETACHABLE_TEST_SAMPLES:-0}
case "$test_samples" in
  *[!0-9]*|'') echo "CDRA_DETACHABLE_TEST_SAMPLES must be an integer" >&2; exit 2 ;;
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
function reactive_ns(leaf, scale, topology) {
  if (leaf == 4096 && scale == "cache" && topology == "packed")
    return 1747.148438
  if (leaf == 4096 && scale == "cache" && topology == "frontier")
    return 1720.890625
  if (leaf == 4096 && scale == "standard" && topology == "packed")
    return 1748.234375
  if (leaf == 4096 && scale == "standard" && topology == "frontier")
    return 1754.218750
  if (leaf == 16384 && scale == "cache" && topology == "packed")
    return 1537.546875
  if (leaf == 16384 && scale == "cache" && topology == "frontier")
    return 1552.875000
  if (leaf == 16384 && scale == "standard" && topology == "packed")
    return 1539.750000
  if (leaf == 16384 && scale == "standard" && topology == "frontier")
    return 1556.109375
  return 0
}
function emit_pair(scale, topology, kind, candidate, baseline,
                   candidate_key, baseline_key, ratio, difference, status) {
  candidate_key = key(scale, candidate "_" topology)
  baseline_key = key(scale, baseline "_" topology)
  if (!(candidate_key in median_time) || !(baseline_key in median_time)) return
  ratio = median_time[candidate_key] / median_time[baseline_key]
  difference = median_time[candidate_key] - median_time[baseline_key]
  status = "below_gate"
  if (noise[candidate_key] > 3 || noise[baseline_key] > 3)
    status = "noisy"
  else if (kind == "surrender_direct" && ratio <= 1.10 && difference <= 50)
    status = "eligible"
  else if (kind == "lifecycle_rebuild" && ratio <= 0.90 && difference <= -100)
    status = "eligible"
  else if (kind == "lifecycle_hold" && ratio <= 1.50 && difference <= 750)
    status = "eligible"
  else if (kind == "activation_ordinary" && ratio <= 1.60 && difference <= 1000)
    status = "eligible"
  print scale, topology, kind, candidate "_" topology,
        baseline "_" topology, sprintf("%.6f", median_time[candidate_key]),
        sprintf("%.6f", median_time[baseline_key]), sprintf("%.6f", ratio),
        sprintf("%.6f", difference), sprintf("%.3f", noise[candidate_key]),
        sprintf("%.3f", noise[baseline_key]), status >> comparisons
  if (status == "eligible") ++eligible_comparisons
}
function emit_reactive(scale, topology, candidate_key, baseline, ratio,
                       difference, status) {
  candidate_key = key(scale, "surrender_" topology)
  if (!(candidate_key in median_time)) return
  baseline = reactive_ns(leaf_bytes[candidate_key], scale, topology)
  if (baseline == 0) return
  ratio = median_time[candidate_key] / baseline
  difference = median_time[candidate_key] - baseline
  status = noise[candidate_key] > 3 ? "noisy" : \
           (ratio <= 0.35 ? "eligible" : "below_gate")
  print scale, topology, "surrender_reactive", "surrender_" topology,
        "frozen_reactive", sprintf("%.6f", median_time[candidate_key]),
        sprintf("%.6f", baseline), sprintf("%.6f", ratio),
        sprintf("%.6f", difference), sprintf("%.3f", noise[candidate_key]),
        "0.000", status >> comparisons
  if (status == "eligible") ++eligible_comparisons
}
NR == 1 {
  expected = "pair\tposition\tsample\tschema\tscale\tvariant\toperations\t" \
             "elapsed_ns\tprefix_leaves\ttail_leaves\ttotal_leaves\t" \
             "retained_leaves\tdecision_released_leaves\tretained_bytes\t" \
             "decision_released_bytes\tprefix_segments\tfinal_segments\t" \
             "prefix_planned_elements\ttail_planned_elements\t" \
             "final_planned_elements\tfinal_element_capacity\tlive_elements\t" \
             "operation_constructors\toperation_copy_moves\t" \
             "operation_destructors\tretained_pointer_failures\t" \
             "live_value_failures\tallocation_calls\trelease_calls\t" \
             "ownership_validation_nodes\trelease_parent_nodes\t" \
             "acquire_searches\tsplit_operations\tcoalesce_operations\t" \
             "builder_full_token_validations\tfull_recovery\tchecksum\t" \
             "timer_boundaries"
  if ($0 != expected) {
    print "unexpected CDRA detachable-tail raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  expected_position = ($1 + 0) % 2 == 1 ? "AB" : "BA"
  if (NF != 38 || $4 != "cdra-builder-detachable-tail-v1" ||
      $1 + 0 <= 0 || $1 != $3 || $2 != expected_position ||
      $7 + 0 <= 0 || $8 + 0 <= 0 || $38 != 2 * $7) {
    print "invalid CDRA detachable-tail row at line " NR > "/dev/stderr"
    exit 3
  }
  group = key($5, $6)
  identity = group SUBSEP $3
  if (identity in seen_sample) {
    print "duplicate CDRA detachable-tail sample at line " NR > "/dev/stderr"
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
    prefix_leaves[group] = $9
    tail_leaves[group] = $10
    total_leaves[group] = $11
    retained_leaves[group] = $12
    released_leaves[group] = $13
    retained_bytes[group] = $14
    released_bytes[group] = $15
    prefix_segments[group] = $16
    final_segments[group] = $17
    prefix_plan[group] = $18
    tail_plan[group] = $19
    final_plan[group] = $20
    final_capacity[group] = $21
    live_elements[group] = $22
    constructors[group] = $23
    copies[group] = $24
    destructors[group] = $25
    pointer_failures[group] = $26
    value_failures[group] = $27
    allocations[group] = $28
    releases[group] = $29
    ownership[group] = $30
    release_parents[group] = $31
    searches[group] = $32
    splits[group] = $33
    coalesces[group] = $34
    builder_validations[group] = $35
    recovery[group] = $36
    checksum[group] = $37
    timer_boundaries[group] = $38
    leaf_bytes[group] = retained_leaves[group] == 0 ? 0 : \
                        retained_bytes[group] / retained_leaves[group]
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
        "operations", "prefix_leaves", "tail_leaves", "total_leaves",
        "retained_leaves", "decision_released_leaves", "retained_bytes",
        "decision_released_bytes", "prefix_segments", "final_segments",
        "prefix_planned_elements", "tail_planned_elements",
        "final_planned_elements", "final_element_capacity", "live_elements",
        "operation_constructors", "operation_copy_moves",
        "operation_destructors", "retained_pointer_failures",
        "live_value_failures", "allocation_calls", "release_calls",
        "ownership_validation_nodes", "release_parent_nodes",
        "acquire_searches", "split_operations", "coalesce_operations",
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
    is_surrender = variant ~ /^surrender_/
    is_direct = variant ~ /^direct_/
    is_lifecycle_surrender = variant ~ /^lifecycle_surrender_/
    is_rebuild = variant ~ /^rebuild_/
    is_hold = variant ~ /^hold_/
    is_whole = variant ~ /^whole_/
    is_activate = variant ~ /^activate_/
    is_lifecycle_activate = variant ~ /^lifecycle_activate_/
    is_ordinary_full = variant ~ /^ordinary_full_/
    surrendered = is_surrender || is_direct || is_lifecycle_surrender || \
                  is_rebuild
    epl = tail_plan[group] / tail_leaves[group]
    expected_samples = test_samples != 0 ? test_samples : 15
    status = "pass"
    if (!stable[group] || count < expected_samples ||
        (test_samples != 0 && count != test_samples) ||
        total_leaves[group] != prefix_leaves[group] + tail_leaves[group] ||
        leaf_bytes[group] + 0 <= 0 ||
        released_bytes[group] != released_leaves[group] * leaf_bytes[group] ||
        prefix_plan[group] != prefix_leaves[group] * epl - 17 ||
        tail_plan[group] != tail_leaves[group] * epl ||
        live_elements[group] != 17 || copies[group] + 0 != 0 ||
        value_failures[group] + 0 != 0 || recovery[group] != 1 ||
        timer_boundaries[group] != operations[group] * 2 ||
        ((scale_of[group] == "cache") &&
         (prefix_leaves[group] != 65 || tail_leaves[group] != 64)) ||
        ((scale_of[group] == "standard") &&
         (prefix_leaves[group] != 513 || tail_leaves[group] != 512)) ||
        (surrendered &&
         (retained_leaves[group] != prefix_leaves[group] ||
          released_leaves[group] != tail_leaves[group] ||
          final_plan[group] != prefix_plan[group] ||
          final_capacity[group] != prefix_leaves[group] * epl)) ||
        (!surrendered &&
         (retained_leaves[group] != total_leaves[group] ||
          released_leaves[group] != 0 ||
          final_plan[group] != prefix_plan[group] + tail_plan[group] ||
          final_capacity[group] != total_leaves[group] * epl)) ||
        ((is_surrender || is_direct) &&
         (constructors[group] != 0 || destructors[group] != 0 ||
          pointer_failures[group] != 0 ||
          allocations[group] != 2 * operations[group] ||
          releases[group] != 2 * operations[group] || ownership[group] == 0 ||
          release_parents[group] == 0 ||
          builder_validations[group] != (is_surrender ? operations[group] : 0))) ||
        (is_lifecycle_surrender &&
         (constructors[group] != 17 * operations[group] ||
          destructors[group] != 17 * operations[group] ||
          pointer_failures[group] != 0 ||
          allocations[group] != 2 * operations[group] ||
          releases[group] != 2 * operations[group] ||
          builder_validations[group] != 2 * operations[group])) ||
        (is_rebuild &&
         (constructors[group] != 34 * operations[group] ||
          destructors[group] != 34 * operations[group] ||
          allocations[group] != 2 * operations[group] ||
          releases[group] != 2 * operations[group] ||
          builder_validations[group] != 2 * operations[group])) ||
        (is_hold &&
         (constructors[group] != 17 * operations[group] ||
          destructors[group] != 17 * operations[group] ||
          allocations[group] != operations[group] ||
          releases[group] != operations[group] ||
          builder_validations[group] != operations[group])) ||
        (is_whole &&
         (constructors[group] != 0 || destructors[group] != 0 ||
          pointer_failures[group] != 0 || ownership[group] == 0 ||
          release_parents[group] != 0 ||
          builder_validations[group] != 0)) ||
        (is_activate &&
         (constructors[group] != 0 || destructors[group] != 0 ||
          pointer_failures[group] != 0 || ownership[group] == 0 ||
          builder_validations[group] != operations[group])) ||
        (is_lifecycle_activate &&
         (constructors[group] != final_plan[group] * operations[group] ||
          destructors[group] != final_plan[group] * operations[group] ||
          pointer_failures[group] != 0 ||
          allocations[group] != 2 * operations[group] ||
          releases[group] != 2 * operations[group] ||
          builder_validations[group] != 2 * operations[group])) ||
        (is_ordinary_full &&
         (constructors[group] != final_plan[group] * operations[group] ||
          destructors[group] != final_plan[group] * operations[group] ||
          allocations[group] != operations[group] ||
          releases[group] != operations[group] ||
          builder_validations[group] != operations[group])) ||
        (!is_surrender && !is_direct && !is_lifecycle_surrender &&
         !is_rebuild && !is_hold && !is_whole && !is_activate &&
         !is_lifecycle_activate && !is_ordinary_full))
      status = "fail"
    if (status == "fail") correctness_failure = 1
    print scale_of[group], variant, count,
          sprintf("%.6f", median_time[group]), sprintf("%.6f", p95),
          sprintf("%.6f", mad), sprintf("%.3f", noise[group]),
          operations[group], prefix_leaves[group], tail_leaves[group],
          total_leaves[group], retained_leaves[group], released_leaves[group],
          retained_bytes[group], released_bytes[group], prefix_segments[group],
          final_segments[group], prefix_plan[group], tail_plan[group],
          final_plan[group], final_capacity[group], live_elements[group],
          constructors[group], copies[group], destructors[group],
          pointer_failures[group], value_failures[group], allocations[group],
          releases[group], ownership[group], release_parents[group],
          searches[group], splits[group], coalesces[group],
          builder_validations[group], recovery[group], checksum[group],
          timer_boundaries[group], status >> summary
  }

  split("cache standard", scales, " ")
  split("packed frontier", topologies, " ")
  split("surrender direct lifecycle_surrender rebuild hold whole activate lifecycle_activate ordinary_full", variants, " ")
  for (s = 1; s <= 2; ++s)
    for (t = 1; t <= 2; ++t)
      for (v = 1; v <= 9; ++v)
        require_group(scales[s], variants[v] "_" topologies[t])

  for (s = 1; s <= 2; ++s) {
    for (t = 1; t <= 2; ++t) {
      topology = topologies[t]
      surrender_key = key(scales[s], "surrender_" topology)
      direct_key = key(scales[s], "direct_" topology)
      hold_key = key(scales[s], "hold_" topology)
      whole_key = key(scales[s], "whole_" topology)
      if (surrender_key in ownership && direct_key in ownership) {
        if (ownership[surrender_key] != ownership[direct_key] ||
            release_parents[surrender_key] != release_parents[direct_key])
          parity_failure = 1
        if (released_bytes[surrender_key] != released_bytes[direct_key] ||
            released_bytes[surrender_key] * 100 < \
                (retained_bytes[surrender_key] + released_bytes[surrender_key]) * 49)
          reclamation_failure = 1
      }
      if ((hold_key in released_bytes && released_bytes[hold_key] != 0) ||
          (whole_key in released_bytes && released_bytes[whole_key] != 0))
        reclamation_failure = 1
      emit_pair(scales[s], topology, "surrender_direct", "surrender", "direct")
      emit_reactive(scales[s], topology)
      emit_pair(scales[s], topology, "lifecycle_rebuild",
                "lifecycle_surrender", "rebuild")
      emit_pair(scales[s], topology, "lifecycle_hold",
                "lifecycle_surrender", "hold")
      emit_pair(scales[s], topology, "activation_ordinary",
                "lifecycle_activate", "ordinary_full")
    }
  }

  print "gate", "status", "detail" > assessment
  matrix_status = missing_groups == 0 && group_count == 36 ? "pass" : "fail"
  correctness_status = !correctness_failure ? "pass" : "fail"
  parity_status = !parity_failure ? "pass" : "fail"
  reclamation_status = !reclamation_failure ? "pass" : "fail"
  timing_status = eligible_comparisons == 20 ? "pass" : "below_gate"
  campaign_status = matrix_status == "pass" && correctness_status == "pass" &&
                    parity_status == "pass" && reclamation_status == "pass" &&
                    timing_status == "pass" ? "eligible" : "stop"
  print "matrix", matrix_status, group_count "/36 groups" >> assessment
  print "correctness", correctness_status,
        correctness_failure ? "invariant failure" : "all rows stable" >> assessment
  print "direct_parity", parity_status,
        parity_failure ? "allocator work differs" : "allocator work exact" >> assessment
  print "reclamation", reclamation_status,
        reclamation_failure ? "byte gate missed" : "exact tail; hold/whole zero" \
        >> assessment
  print "timing", timing_status,
        (eligible_comparisons + 0) "/20 decisive comparisons" >> assessment
  print "campaign", campaign_status, "precommitted retain gate" >> assessment
  if (missing_groups || group_count != 36 || correctness_failure ||
      parity_failure || reclamation_failure)
    exit 3
}
' "$raw"
