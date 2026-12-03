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
test_samples=${CDRA_TICKET_TEST_SAMPLES:-0}
test_matrix=${CDRA_TICKET_TEST_MATRIX:-1}
case "$test_samples" in
  *[!0-9]*|'') echo "CDRA_TICKET_TEST_SAMPLES must be an integer" >&2; exit 2 ;;
esac
case "$test_matrix" in
  0|1) ;;
  *) echo "CDRA_TICKET_TEST_MATRIX must be 0 or 1" >&2; exit 2 ;;
esac
for output in "$summary" "$comparisons" "$assessment"; do
  if [ "$output" = "$raw" ]; then
    echo "analyzer outputs must not overwrite raw input" >&2
    exit 2
  fi
done

awk -F '\t' -v OFS='\t' -v summary="$summary" \
  -v comparisons="$comparisons" -v assessment="$assessment" \
  -v test_samples="$test_samples" -v test_matrix="$test_matrix" '
function abs(value) { return value < 0 ? -value : value }
function topology(variant) {
  return variant ~ /_frontier$/ ? "frontier" : "packed"
}
function group_key(comparison, scale, variant, side) {
  return comparison "|" scale "|" topology(variant) "|" side
}
function comparison_key(comparison, scale, variant) {
  return comparison "|" scale "|" topology(variant)
}
function observation_key(metric, group, position) {
  return metric SUBSEP group SUBSEP position
}
function sort_observations(metric, group, count, i, j, temporary) {
  for (i = 2; i <= count; ++i) {
    temporary = observations[observation_key(metric, group, i)]
    j = i - 1
    while (j >= 1 && observations[observation_key(metric, group, j)] > temporary) {
      observations[observation_key(metric, group, j + 1)] = \
          observations[observation_key(metric, group, j)]
      --j
    }
    observations[observation_key(metric, group, j + 1)] = temporary
  }
}
function median(metric, group, count, middle) {
  middle = int(count / 2)
  if (count % 2) return observations[observation_key(metric, group, middle + 1)]
  return (observations[observation_key(metric, group, middle)] + \
          observations[observation_key(metric, group, middle + 1)]) / 2
}
function require_comparison(name, scale, topo, candidate, baseline) {
  candidate = name "|" scale "|" topo "|A"
  baseline = name "|" scale "|" topo "|B"
  if (!(candidate in sample_count) || !(baseline in sample_count))
    ++missing_comparisons
}
function emit_comparison(name, scale, topo, candidate, baseline, ratio,
                         difference, status) {
  candidate = name "|" scale "|" topo "|A"
  baseline = name "|" scale "|" topo "|B"
  if (!(candidate in median_time) || !(baseline in median_time)) return
  ratio = median_time[candidate] / median_time[baseline]
  difference = median_time[candidate] - median_time[baseline]
  status = "below_gate"
  if (noise[candidate] > 3 || noise[baseline] > 3) status = "noisy"
  else if (name == "hot_ticket_disabled" && ratio <= 0.30 && difference <= -20)
    status = "eligible"
  else if (name == "hot_ticket_enabled" && ratio <= 0.35)
    status = "eligible"
  else if (name == "hot_enabled_disabled" && ratio <= 1.10 && difference <= 10)
    status = "eligible"
  else if (name == "exact_ticket_enabled" && ratio <= 0.70 && difference <= -20)
    status = "eligible"
  else if (name == "exact_enabled_disabled" && ratio <= 1.10 && difference <= 15)
    status = "eligible"
  else if (name == "tail_ticket_enabled" && ratio <= 0.75 && difference <= -50)
    status = "eligible"
  else if (name == "tail_ticket_rebuild" && ratio <= 0.90 && difference <= -100)
    status = "eligible"
  else if (name == "composite_enabled_disabled" && ratio <= 1.10 && difference <= 25)
    status = "eligible"
  else if (name == "refresh_enabled" && ratio <= 1.20 && difference <= 25)
    status = "eligible"
  else if (name == "stale_fallback_enabled" && ratio <= 1.15 && difference <= 25)
    status = "eligible"
  else if (name == "stale_reject_budget" && median_time[candidate] <= 30)
    status = "eligible"
  print name, scale, topo, variant[candidate], variant[baseline],
        sprintf("%.6f", median_time[candidate]),
        sprintf("%.6f", median_time[baseline]), sprintf("%.6f", ratio),
        sprintf("%.6f", difference), sprintf("%.3f", noise[candidate]),
        sprintf("%.3f", noise[baseline]), status >> comparisons
  if (status == "eligible") ++eligible_comparisons
}
NR == 1 {
  expected = "comparison\tpair\tposition\tside\tschema\tworkload\tscale\tvariant\t" \
             "operations\telapsed_ns\tprefix_leaves\ttail_leaves\ttotal_leaves\t" \
             "decision_released_leaves\tdecision_released_bytes\tlive_elements\t" \
             "operation_constructors\toperation_copy_moves\toperation_destructors\t" \
             "retained_pointer_failures\tlive_value_failures\tallocation_calls\t" \
             "release_calls\townership_validation_nodes\trelease_parent_nodes\t" \
             "claim_preflight_nodes\tclaim_commit_nodes\tsplit_operations\t" \
             "coalesce_operations\tgeneration_start\tgeneration_end\t" \
             "generation_delta\tticket_refresh_attempts\tticket_refresh_successes\t" \
             "ticket_release_attempts\tticket_release_successes\t" \
             "ticket_fast_releases\tticket_stale_rejections\t" \
             "ticket_fallback_releases\tticket_target_state_reads\t" \
             "stale_mutations\tfull_recovery\tchecksum\ttimer_boundaries\t" \
             "allocator_bytes\tticket_bytes"
  if ($0 != expected) {
    print "unexpected CDRA release-ticket raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  expected_position = ($2 + 0) % 2 ? "AB" : "BA"
  if (NF != 46 || $5 != "cdra-quiescent-release-ticket-v1" ||
      $1 == "" || $2 + 0 <= 0 || $3 != expected_position ||
      ($4 != "A" && $4 != "B") || $9 + 0 <= 0 || $10 + 0 <= 0 ||
      $44 != 2 * $9) {
    print "invalid CDRA release-ticket row at line " NR > "/dev/stderr"
    exit 3
  }
  group = group_key($1, $7, $8, $4)
  identity = group SUBSEP $2
  if (identity in seen_sample) {
    print "duplicate CDRA release-ticket sample at line " NR > "/dev/stderr"
    exit 3
  }
  seen_sample[identity] = 1
  signature = $9
  for (field = 11; field <= 46; ++field)
    signature = signature SUBSEP $field
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    comparison[group] = $1
    side[group] = $4
    workload[group] = $6
    scale[group] = $7
    variant[group] = $8
    invariant[group] = signature
    stable[group] = 1
    operations[group] = $9
    prefix_leaves[group] = $11
    tail_leaves[group] = $12
    total_leaves[group] = $13
    released_leaves[group] = $14
    released_bytes[group] = $15
    live_elements[group] = $16
    constructors[group] = $17
    copies[group] = $18
    destructors[group] = $19
    pointer_failures[group] = $20
    value_failures[group] = $21
    allocations[group] = $22
    releases[group] = $23
    ownership[group] = $24
    release_parents[group] = $25
    claim_preflight[group] = $26
    claim_commit[group] = $27
    splits[group] = $28
    coalesces[group] = $29
    generation_start[group] = $30
    generation_end[group] = $31
    generation_delta[group] = $32
    refresh_attempts[group] = $33
    refresh_successes[group] = $34
    ticket_attempts[group] = $35
    ticket_successes[group] = $36
    fast_releases[group] = $37
    stale_rejections[group] = $38
    fallback_releases[group] = $39
    target_reads[group] = $40
    stale_mutations[group] = $41
    recovery[group] = $42
    checksum[group] = $43
    timer_boundaries[group] = $44
    allocator_bytes[group] = $45
    ticket_bytes[group] = $46
  } else if (signature != invariant[group]) stable[group] = 0
  position = ++sample_count[group]
  observations[observation_key("time", group, position)] = ($10 + 0) / ($9 + 0)
}
END {
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }
  print "comparison", "side", "workload", "scale", "variant", "samples",
        "median_ns_per_operation", "p95_ns_per_operation",
        "mad_ns_per_operation", "noise_percent", "operations",
        "ownership_validation_nodes", "release_parent_nodes",
        "generation_delta", "ticket_refresh_attempts",
        "ticket_refresh_successes", "ticket_release_attempts",
        "ticket_release_successes", "ticket_fast_releases",
        "ticket_stale_rejections", "ticket_fallback_releases",
        "ticket_target_state_reads", "decision_released_bytes",
        "allocator_bytes", "ticket_bytes", "status" > summary
  print "comparison", "scale", "topology", "candidate", "baseline",
        "candidate_ns", "baseline_ns", "ratio", "difference_ns",
        "candidate_noise_percent", "baseline_noise_percent", "status" \
        > comparisons

  expected_samples = test_samples != 0 ? test_samples : 15
  for (group_index = 1; group_index <= group_count; ++group_index) {
    group = groups[group_index]
    count = sample_count[group]
    sort_observations("time", group, count)
    median_time[group] = median("time", group, count)
    p95_index = int(count * 0.95)
    if (p95_index < count * 0.95) ++p95_index
    if (p95_index < 1) p95_index = 1
    p95 = observations[observation_key("time", group, p95_index)]
    for (sample = 1; sample <= count; ++sample)
      observations[observation_key("deviation", group, sample)] = abs( \
          observations[observation_key("time", group, sample)] - median_time[group])
    sort_observations("deviation", group, count)
    mad = median("deviation", group, count)
    noise[group] = median_time[group] == 0 ? 0 : mad * 100 / median_time[group]

    candidate_build = variant[group] ~ /^(enabled|ticket|reject|fallback)_/
    ticket_mode = variant[group] ~ /^ticket_/
    expected_generation = 0
    if (candidate_build) {
      expected_generation = 2 * operations[group]
      if (workload[group] == "tail_lifecycle" || workload[group] == "stale")
        expected_generation = 4 * operations[group]
    }
    expected_constructors = 0
    if (workload[group] == "tail_lifecycle")
      expected_constructors = (variant[group] ~ /^rebuild_/ ? 34 : 17) * operations[group]
    expected_allocations = operations[group]
    if (workload[group] == "tail_lifecycle") expected_allocations *= 2
    status = "pass"
    if (!stable[group] || count < expected_samples ||
        (test_samples != 0 && count != test_samples) ||
        total_leaves[group] != prefix_leaves[group] + tail_leaves[group] ||
        released_leaves[group] != tail_leaves[group] ||
        tail_leaves[group] == 0 ||
        released_bytes[group] / tail_leaves[group] !~ /^(4096|16384)$/ ||
        released_bytes[group] * 100 < total_leaves[group] * \
                                            (released_bytes[group] / tail_leaves[group]) * 49 ||
        live_elements[group] != 17 || copies[group] != 0 ||
        constructors[group] != expected_constructors ||
        destructors[group] != expected_constructors ||
        pointer_failures[group] != 0 || value_failures[group] != 0 ||
        allocations[group] != expected_allocations ||
        releases[group] != expected_allocations || recovery[group] != 1 ||
        timer_boundaries[group] != 2 * operations[group] ||
        generation_delta[group] != expected_generation ||
        (!candidate_build &&
         (generation_start[group] != 0 || generation_end[group] != 0 ||
          allocator_bytes[group] != 224 || ticket_bytes[group] != 0)) ||
        (candidate_build &&
         (generation_start[group] == 0 || generation_end[group] == 0 ||
          allocator_bytes[group] <= 224 || allocator_bytes[group] > 304 ||
          ticket_bytes[group] != 32)) ||
        ((workload[group] == "hot" || workload[group] == "exact_lifecycle") &&
         ticket_mode &&
         (ownership[group] != 0 || target_reads[group] != operations[group] ||
          ticket_attempts[group] != operations[group] ||
          ticket_successes[group] != operations[group] ||
          fast_releases[group] != operations[group])) ||
        (workload[group] == "refresh" &&
         (refresh_attempts[group] != operations[group] ||
          refresh_successes[group] != operations[group] ||
          ticket_attempts[group] != operations[group] ||
          ticket_successes[group] != operations[group] ||
          fast_releases[group] != operations[group] ||
          target_reads[group] != operations[group])) ||
        (workload[group] == "tail_lifecycle" && ticket_mode &&
         (ticket_attempts[group] != operations[group] ||
          ticket_successes[group] != operations[group] ||
          fast_releases[group] != operations[group] ||
          target_reads[group] != operations[group])) ||
        (workload[group] == "stale" && variant[group] ~ /^reject_/ &&
         (ticket_attempts[group] != operations[group] ||
          ticket_successes[group] != 0 ||
          stale_rejections[group] != operations[group] ||
          fallback_releases[group] != 0 ||
          stale_mutations[group] != operations[group])) ||
        (workload[group] == "stale" && variant[group] ~ /^fallback_/ &&
         (ticket_attempts[group] != operations[group] ||
          ticket_successes[group] != operations[group] ||
          stale_rejections[group] != 0 ||
          fallback_releases[group] != operations[group] ||
          stale_mutations[group] != operations[group])) ||
        (!ticket_mode && workload[group] != "refresh" &&
         workload[group] != "stale" &&
         (refresh_attempts[group] != 0 || refresh_successes[group] != 0 ||
          ticket_attempts[group] != 0 || ticket_successes[group] != 0 ||
          fast_releases[group] != 0 || stale_rejections[group] != 0 ||
          fallback_releases[group] != 0 || target_reads[group] != 0)))
      status = "fail"
    if (status == "fail") correctness_failure = 1
    print comparison[group], side[group], workload[group], scale[group],
          variant[group], count, sprintf("%.6f", median_time[group]),
          sprintf("%.6f", p95), sprintf("%.6f", mad),
          sprintf("%.3f", noise[group]), operations[group], ownership[group],
          release_parents[group], generation_delta[group],
          refresh_attempts[group], refresh_successes[group],
          ticket_attempts[group], ticket_successes[group], fast_releases[group],
          stale_rejections[group], fallback_releases[group], target_reads[group],
          released_bytes[group], allocator_bytes[group], ticket_bytes[group],
          status >> summary
  }

  split("cache standard", scales, " ")
  split("packed frontier", topologies, " ")
  split("hot_ticket_disabled hot_ticket_enabled hot_enabled_disabled exact_ticket_enabled exact_enabled_disabled tail_ticket_enabled tail_ticket_rebuild composite_enabled_disabled refresh_enabled", regular, " ")
  if (test_matrix) {
    for (s = 1; s <= 2; ++s)
      for (t = 1; t <= 2; ++t) {
        for (c = 1; c <= 9; ++c)
          require_comparison(regular[c], scales[s], topologies[t])
        if (scales[s] == "cache") {
          require_comparison("stale_fallback_enabled", scales[s], topologies[t])
          require_comparison("stale_reject_budget", scales[s], topologies[t])
        }
      }
  }

  for (s = 1; s <= 2; ++s)
    for (t = 1; t <= 2; ++t) {
      for (c = 1; c <= 9; ++c)
        emit_comparison(regular[c], scales[s], topologies[t])
      if (scales[s] == "cache") {
        emit_comparison("stale_fallback_enabled", scales[s], topologies[t])
        emit_comparison("stale_reject_budget", scales[s], topologies[t])
      }
    }

  for (s = 1; s <= 2; ++s)
    for (t = 1; t <= 2; ++t) {
      topo = topologies[t]
      fast = "hot_ticket_disabled|" scales[s] "|" topo "|A"
      ordinary = "hot_ticket_disabled|" scales[s] "|" topo "|B"
      if (fast in release_parents && ordinary in release_parents) {
        if (release_parents[fast] != release_parents[ordinary] ||
            ownership[fast] != 0 || ownership[ordinary] == 0 ||
            target_reads[fast] != operations[fast])
          work_failure = 1
      }
    }

  print "gate", "status", "detail" > assessment
  expected_groups = test_matrix ? 80 : group_count
  expected_comparisons = test_matrix ? 40 : int(group_count / 2)
  matrix_status = missing_comparisons == 0 && group_count == expected_groups ? "pass" : "fail"
  correctness_status = correctness_failure ? "fail" : "pass"
  work_status = work_failure ? "fail" : "pass"
  timing_status = eligible_comparisons == expected_comparisons ? "pass" : "below_gate"
  campaign_status = matrix_status == "pass" && correctness_status == "pass" &&
                    work_status == "pass" && timing_status == "pass" ?
                    "eligible" : "stop"
  print "matrix", matrix_status, group_count "/" expected_groups " groups" >> assessment
  print "correctness", correctness_status,
        correctness_failure ? "row invariant failure" : "all rows stable" >> assessment
  print "work_reduction", work_status,
        work_failure ? "fast-path work mismatch" : "root walk removed; coalescing exact" >> assessment
  print "timing", timing_status,
        eligible_comparisons "/" expected_comparisons " comparisons" >> assessment
  print "campaign", campaign_status, "precommitted retain gate" >> assessment
  if (matrix_status == "fail" || correctness_failure || work_failure) exit 3
}
' "$raw"
