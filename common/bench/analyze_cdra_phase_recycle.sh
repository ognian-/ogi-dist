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
test_samples=${CDRA_PHASE_TEST_SAMPLES:-0}
test_matrix=${CDRA_PHASE_TEST_MATRIX:-1}
case "$test_samples" in
  *[!0-9]*|'') echo "CDRA_PHASE_TEST_SAMPLES must be an integer" >&2; exit 2 ;;
esac
case "$test_matrix" in
  0|1) ;;
  *) echo "CDRA_PHASE_TEST_MATRIX must be 0 or 1" >&2; exit 2 ;;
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
function topology_of(variant) {
  return variant ~ /_frontier$/ ? "frontier" : "packed"
}
function group_key(name, scale, occupancy, reuse, topology, side) {
  return name "|" scale "|" occupancy "|" reuse "|" topology "|" side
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
function is_applicable(name, occupancy, reuse) {
  if (name == "phase_rebuild" || name == "phase_exact" ||
      name == "phase_bump") return 1
  if (name == "isolation_rebuild")
    return occupancy == "high" && reuse == 4
  if (name == "value_phase_rebuild")
    return occupancy == "high" && reuse == 16
  return 0
}
function is_decisive(name, reuse) {
  return name == "phase_rebuild" ||
         (name == "phase_bump" && reuse == 16) ||
         name == "isolation_rebuild" || name == "value_phase_rebuild"
}
function require_comparison(name, scale, occupancy, reuse, topology, a, b) {
  if (!is_applicable(name, occupancy, reuse)) return
  a = group_key(name, scale, occupancy, reuse, topology, "A")
  b = group_key(name, scale, occupancy, reuse, topology, "B")
  if (!(a in sample_count) || !(b in sample_count)) ++missing_comparisons
}
function emit_comparison(name, scale, occupancy, reuse, topology,
                         a, b, ratio, difference, tax, status) {
  if (!is_applicable(name, occupancy, reuse)) return
  a = group_key(name, scale, occupancy, reuse, topology, "A")
  b = group_key(name, scale, occupancy, reuse, topology, "B")
  if (!(a in median_time) || !(b in median_time)) return
  ratio = median_time[a] / median_time[b]
  difference = median_time[a] - median_time[b]
  tax = difference / reuse
  status = "context"
  if (is_decisive(name, reuse)) {
    status = "below_gate"
    ++decisive_comparisons
    if (noise[a] > 5 || noise[b] > 5) status = "noisy"
    else if (name == "phase_rebuild" && reuse == 1 && ratio <= 1.25)
      status = "eligible"
    else if (name == "phase_rebuild" && reuse == 4 &&
             ratio <= 0.75 && difference <= -200)
      status = "eligible"
    else if (name == "phase_rebuild" && reuse == 16 &&
             ratio <= 0.45 && difference <= -1000)
      status = "eligible"
    else if (name == "phase_bump" && reuse == 16 && tax <= 200)
      status = "eligible"
    else if (name == "value_phase_rebuild" &&
             ratio <= 0.60 && difference <= -1000)
      status = "eligible"
    else if (name == "isolation_rebuild" &&
             ratio <= 1.05 && difference <= 15)
      status = "eligible"
    if (status == "eligible") ++eligible_comparisons
  }
  ++emitted_comparisons
  print name, scale, occupancy, reuse, topology, variant[a], variant[b],
        sprintf("%.6f", median_time[a]), sprintf("%.6f", median_time[b]),
        sprintf("%.6f", ratio), sprintf("%.6f", difference),
        sprintf("%.6f", tax), sprintf("%.3f", noise[a]),
        sprintf("%.3f", noise[b]), status >> comparisons
}
function bit_count(value, count) {
  count = 0
  while (value > 0) {
    if (value % 2) ++count
    value = int(value / 2)
  }
  return count
}
NR == 1 {
  expected = "comparison\tpair\tposition\tside\tschema\tworkload\tscale\t" \
             "occupancy\treuse\tvariant\toperations\telapsed_ns\t" \
             "envelope_leaves\tlive_leaves\tsegment_count\tinner_cycles\t" \
             "allocation_calls\trelease_calls\trecycle_calls\t" \
             "peak_reserved_bytes\tpeak_live_bytes\t" \
             "reserved_per_live_milli\tplan_attempts\t" \
             "envelope_visited_nodes\tfallback_visited_nodes\t" \
             "claim_preflight_nodes\tclaim_commit_nodes\t" \
             "ownership_validation_nodes\trelease_parent_nodes\t" \
             "split_operations\tcoalesce_operations\tdirectory_bytes\t" \
             "allocator_bytes\tbuilder_bytes\tbump_bytes\t" \
             "operation_constructors\toperation_copy_moves\t" \
             "operation_destructors\tstable_address_failures\t" \
             "live_value_failures\tglobal_mutation_failures\t" \
             "full_recovery\tchecksum\ttimer_boundaries"
  if ($0 != expected) {
    print "unexpected CDRA phase-recycle raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  expected_position = ($2 + 0) % 2 ? "AB" : "BA"
  if (NF != 44 || $5 != "cdra-phase-recycle-v1" || $1 == "" ||
      $2 + 0 <= 0 || $3 != expected_position ||
      ($4 != "A" && $4 != "B") || $11 + 0 <= 0 || $12 + 0 <= 0 ||
      ($7 != "cache" && $7 != "standard") ||
      ($8 != "half" && $8 != "high") ||
      ($9 != 1 && $9 != 4 && $9 != 16)) {
    print "invalid CDRA phase-recycle row at line " NR > "/dev/stderr"
    exit 3
  }
  topology = topology_of($10)
  group = group_key($1, $7, $8, $9, topology, $4)
  identity = group SUBSEP $2
  if (identity in seen_sample) {
    print "duplicate CDRA phase-recycle sample at line " NR > "/dev/stderr"
    exit 3
  }
  seen_sample[identity] = 1
  signature = $11
  for (field = 13; field <= 44; ++field)
    signature = signature SUBSEP $field
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    comparison[group] = $1
    side[group] = $4
    workload[group] = $6
    scale[group] = $7
    occupancy[group] = $8
    reuse[group] = $9 + 0
    topology_name[group] = topology
    variant[group] = $10
    invariant[group] = signature
    stable[group] = 1
    operations[group] = $11 + 0
    envelope_leaves[group] = $13 + 0
    live_leaves[group] = $14 + 0
    segments[group] = $15 + 0
    inner_cycles[group] = $16 + 0
    allocations[group] = $17 + 0
    releases[group] = $18 + 0
    recycles[group] = $19 + 0
    reserved[group] = $20 + 0
    live_bytes[group] = $21 + 0
    reserved_ratio[group] = $22 + 0
    plans[group] = $23 + 0
    envelope_visits[group] = $24 + 0
    fallback[group] = $25 + 0
    preflight[group] = $26 + 0
    commit[group] = $27 + 0
    ownership[group] = $28 + 0
    release_parent[group] = $29 + 0
    splits[group] = $30 + 0
    coalesces[group] = $31 + 0
    directory_bytes[group] = $32 + 0
    allocator_bytes[group] = $33 + 0
    builder_bytes[group] = $34 + 0
    bump_bytes[group] = $35 + 0
    constructors[group] = $36 + 0
    copies[group] = $37 + 0
    destructors[group] = $38 + 0
    address_failures[group] = $39 + 0
    value_failures[group] = $40 + 0
    mutation_failures[group] = $41 + 0
    recovery[group] = $42 + 0
    boundaries[group] = $44 + 0
  } else if (signature != invariant[group]) stable[group] = 0
  position = ++sample_count[group]
  observations[observation_key("time", group, position)] = ($12 + 0) / ($11 + 0)
}
END {
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }
  print "comparison", "side", "workload", "scale", "occupancy", "reuse",
        "topology", "variant", "samples", "median_ns_per_phase",
        "median_ns_per_generation", "p95_ns_per_phase", "mad_ns_per_phase",
        "noise_percent", "operations", "envelope_leaves", "live_leaves",
        "segment_count", "inner_cycles", "allocation_calls", "release_calls",
        "recycle_calls", "peak_reserved_bytes", "peak_live_bytes",
        "reserved_per_live_milli", "plan_attempts", "envelope_visited_nodes",
        "fallback_visited_nodes", "claim_preflight_nodes", "claim_commit_nodes",
        "ownership_validation_nodes", "release_parent_nodes",
        "split_operations", "coalesce_operations", "directory_bytes",
        "allocator_bytes", "builder_bytes", "bump_bytes",
        "operation_constructors", "operation_copy_moves",
        "operation_destructors", "stable_address_failures",
        "live_value_failures", "global_mutation_failures", "full_recovery",
        "timer_boundaries", "status" > summary
  print "comparison", "scale", "occupancy", "reuse", "topology",
        "candidate", "baseline", "candidate_ns_per_phase",
        "baseline_ns_per_phase", "ratio", "difference_ns_per_phase",
        "difference_ns_per_generation", "candidate_noise_percent",
        "baseline_noise_percent", "status" > comparisons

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

    expected_envelope = scale[group] == "cache" ? 256 : 2048
    expected_live = workload[group] == "value" ? 1 : \
        (occupancy[group] == "half" ? expected_envelope / 2 : \
         (scale[group] == "cache" ? 205 : 1639))
    is_phase = variant[group] ~ /^(phase|value_phase)_/
    is_rebuild = variant[group] ~ /^(rebuild|value_rebuild)_/
    is_exact = variant[group] ~ /^exact_/
    is_bump = variant[group] ~ /^bump_/
    expected_segments = (is_phase || is_bump || workload[group] == "value") ? \
        1 : bit_count(expected_live)
    expected_global_calls = (is_phase || is_bump) ? operations[group] : \
        inner_cycles[group]
    expected_recycles = (is_phase || is_bump) ? inner_cycles[group] : 0
    reserved_leaf_divisor = (is_phase || is_bump || workload[group] == "value") ? \
        expected_envelope : expected_live
    row_leaf_bytes = reserved_leaf_divisor == 0 ? 0 : \
        int(reserved[group] / reserved_leaf_divisor)
    expected_live_bytes = workload[group] == "value" ? 68 : \
        expected_live * row_leaf_bytes
    expected_ratio = expected_live_bytes == 0 ? 0 : \
        int(reserved[group] * 1000 / expected_live_bytes)
    expected_directory = is_bump ? 0 : 128
    expected_builder = (is_phase || is_rebuild) ? 216 : 0
    expected_bump = is_bump ? 24 : 0
    expected_constructors = workload[group] == "value" ? \
        inner_cycles[group] * 17 : 0
    status = "pass"
    if (!stable[group] || count < expected_samples ||
        (test_samples != 0 && count != test_samples) ||
        envelope_leaves[group] != expected_envelope ||
        live_leaves[group] != expected_live ||
        segments[group] != expected_segments ||
        inner_cycles[group] != operations[group] * reuse[group] ||
        allocations[group] != expected_global_calls ||
        releases[group] != expected_global_calls ||
        recycles[group] != expected_recycles || reserved[group] == 0 ||
        reserved[group] % reserved_leaf_divisor != 0 ||
        (row_leaf_bytes != 4096 && row_leaf_bytes != 16384) ||
        (benchmark_leaf_bytes != 0 && benchmark_leaf_bytes != row_leaf_bytes) ||
        live_bytes[group] != expected_live_bytes ||
        reserved_ratio[group] != expected_ratio ||
        plans[group] != ((is_phase || is_rebuild) ? allocations[group] : 0) ||
        directory_bytes[group] != expected_directory ||
        allocator_bytes[group] != 224 || builder_bytes[group] != expected_builder ||
        bump_bytes[group] != expected_bump ||
        constructors[group] != expected_constructors ||
        destructors[group] != expected_constructors || copies[group] != 0 ||
        address_failures[group] != 0 || value_failures[group] != 0 ||
        mutation_failures[group] != 0 || recovery[group] != 1 ||
        boundaries[group] != 2) status = "fail"
    if (benchmark_leaf_bytes == 0) benchmark_leaf_bytes = row_leaf_bytes
    if (status == "fail") correctness_failure = 1
    print comparison[group], side[group], workload[group], scale[group],
          occupancy[group], reuse[group], topology_name[group], variant[group],
          count, sprintf("%.6f", median_time[group]),
          sprintf("%.6f", median_time[group] / reuse[group]),
          sprintf("%.6f", p95), sprintf("%.6f", mad),
          sprintf("%.3f", noise[group]), operations[group],
          envelope_leaves[group], live_leaves[group], segments[group],
          inner_cycles[group], allocations[group], releases[group],
          recycles[group], reserved[group], live_bytes[group],
          reserved_ratio[group], plans[group], envelope_visits[group],
          fallback[group], preflight[group], commit[group], ownership[group],
          release_parent[group], splits[group], coalesces[group],
          directory_bytes[group], allocator_bytes[group], builder_bytes[group],
          bump_bytes[group], constructors[group], copies[group],
          destructors[group], address_failures[group], value_failures[group],
          mutation_failures[group], recovery[group], boundaries[group], status \
          >> summary
  }

  split("phase_rebuild phase_exact phase_bump isolation_rebuild value_phase_rebuild", names, " ")
  split("cache standard", scales, " ")
  split("half high", occupancies, " ")
  split("1 4 16", reuses, " ")
  split("packed frontier", topologies, " ")
  if (test_matrix)
    for (n = 1; n <= 5; ++n)
      for (s = 1; s <= 2; ++s)
        for (o = 1; o <= 2; ++o)
          for (r = 1; r <= 3; ++r)
            for (t = 1; t <= 2; ++t)
              require_comparison(names[n], scales[s], occupancies[o],
                                 reuses[r], topologies[t])
  for (n = 1; n <= 5; ++n)
    for (s = 1; s <= 2; ++s)
      for (o = 1; o <= 2; ++o)
        for (r = 1; r <= 3; ++r)
          for (t = 1; t <= 2; ++t)
            emit_comparison(names[n], scales[s], occupancies[o],
                            reuses[r], topologies[t])

  for (s = 1; s <= 2; ++s)
    for (o = 1; o <= 2; ++o)
      for (r = 1; r <= 3; ++r)
        for (t = 1; t <= 2; ++t) {
          a = group_key("phase_rebuild", scales[s], occupancies[o],
                        reuses[r], topologies[t], "A")
          b = group_key("phase_rebuild", scales[s], occupancies[o],
                        reuses[r], topologies[t], "B")
          if (a in plans && b in plans &&
              (allocations[a] * reuses[r] != allocations[b] ||
               releases[a] * reuses[r] != releases[b] ||
               plans[a] * reuses[r] != plans[b] ||
               recycles[a] != inner_cycles[a])) work_failure = 1
        }

  expected_groups = test_matrix ? 160 : group_count
  expected_comparisons = test_matrix ? 80 : int(group_count / 2)
  expected_decisive = test_matrix ? 40 : decisive_comparisons
  matrix_status = missing_comparisons == 0 && group_count == expected_groups && \
                  emitted_comparisons == expected_comparisons ? "pass" : "fail"
  correctness_status = correctness_failure ? "fail" : "pass"
  work_status = work_failure ? "fail" : "pass"
  timing_status = eligible_comparisons == expected_decisive ? "pass" : "below_gate"
  campaign_status = matrix_status == "pass" && correctness_status == "pass" && \
                    work_status == "pass" && timing_status == "pass" ? \
                    "eligible" : "stop"
  print "gate", "status", "detail" > assessment
  print "matrix", matrix_status, group_count "/" expected_groups " groups" >> assessment
  print "correctness", correctness_status,
        correctness_failure ? "row invariant failure" : "all rows stable" >> assessment
  print "capacity", correctness_status,
        correctness_failure ? "capacity/accounting mismatch" : "explicit ratios exact" >> assessment
  print "work_reduction", work_status,
        work_failure ? "precommitted work mismatch" : "one entry/exit per phase" >> assessment
  print "timing", timing_status,
        eligible_comparisons "/" expected_decisive " decisive comparisons" >> assessment
  print "campaign", campaign_status, "precommitted retain gate" >> assessment
  if (matrix_status == "fail" || correctness_failure || work_failure) exit 3
}
' "$raw"
