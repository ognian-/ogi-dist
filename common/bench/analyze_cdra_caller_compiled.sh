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
test_samples=${CDRA_COMPILED_TEST_SAMPLES:-0}
test_matrix=${CDRA_COMPILED_TEST_MATRIX:-1}
case "$test_samples" in
  *[!0-9]*|'') echo "CDRA_COMPILED_TEST_SAMPLES must be an integer" >&2; exit 2 ;;
esac
case "$test_matrix" in
  0|1) ;;
  *) echo "CDRA_COMPILED_TEST_MATRIX must be 0 or 1" >&2; exit 2 ;;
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
function group_key(name, scale, topology, side) {
  return name "|" scale "|" topology "|" side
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
function comparison_required(name) { return name != "context_chain" }
function require_comparison(name, scale, topology, a, b) {
  a = group_key(name, scale, topology, "A")
  b = group_key(name, scale, topology, "B")
  if (!(a in sample_count) || !(b in sample_count)) ++missing_comparisons
}
function emit_comparison(name, scale, topology, a, b, ratio, difference,
                         status) {
  a = group_key(name, scale, topology, "A")
  b = group_key(name, scale, topology, "B")
  if (!(a in median_time) || !(b in median_time)) return
  ratio = median_time[a] / median_time[b]
  difference = median_time[a] - median_time[b]
  status = "below_gate"
  if (name == "context_chain") status = "context"
  else if (noise[a] > 3 || noise[b] > 3) status = "noisy"
  else if (name == "hot_compiled_dynamic" && ratio <= 0.80 && difference <= -30)
    status = "eligible"
  else if (name == "exact_compiled_exact" && ratio <= 0.75 && difference <= -40)
    status = "eligible"
  else if (name == "first_compiled_dynamic" && ratio <= 1.25)
    status = "eligible"
  else if (name == "builder_compiled_dynamic" && ratio <= 0.85 && difference <= -75)
    status = "eligible"
  else if (name == "reject_compiled_dynamic" && difference <= 30)
    status = "eligible"
  else if (name ~ /^isolation_/ && ratio <= 1.05 && difference <= 10)
    status = "eligible"
  print name, scale, topology, variant[a], variant[b],
        sprintf("%.6f", median_time[a]), sprintf("%.6f", median_time[b]),
        sprintf("%.6f", ratio), sprintf("%.6f", difference),
        sprintf("%.3f", noise[a]), sprintf("%.3f", noise[b]), status \
        >> comparisons
  ++emitted_comparisons
  if (comparison_required(name)) {
    ++decisive_comparisons
    if (status == "eligible") ++eligible_comparisons
  }
}
NR == 1 {
  expected = "comparison\tpair\tposition\tside\tschema\tworkload\tscale\tvariant\t" \
             "operations\telapsed_ns\tleaf_count\tsegment_count\tcompile_calls\t" \
             "replay_calls\tdynamic_calls\treject_calls\tplan_attempts\t" \
             "envelope_visited_nodes\tfallback_visited_nodes\t" \
             "claim_preflight_nodes\tclaim_commit_nodes\t" \
             "ownership_validation_nodes\trelease_parent_nodes\t" \
             "split_operations\tcoalesce_operations\tprogram_bytes\tlease_bytes\t" \
             "allocator_bytes\tbuilder_bytes\toperation_constructors\t" \
             "operation_copy_moves\toperation_destructors\t" \
             "stable_address_failures\tlive_value_failures\t" \
             "rejection_mutations\tfull_recovery\tchecksum\ttimer_boundaries"
  if ($0 != expected) {
    print "unexpected CDRA caller-compiled raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  expected_position = ($2 + 0) % 2 ? "AB" : "BA"
  if (NF != 38 || $5 != "cdra-caller-compiled-v1" || $1 == "" ||
      $2 + 0 <= 0 || $3 != expected_position ||
      ($4 != "A" && $4 != "B") || $9 + 0 <= 0 || $10 + 0 <= 0) {
    print "invalid CDRA caller-compiled row at line " NR > "/dev/stderr"
    exit 3
  }
  topology = topology_of($8)
  group = group_key($1, $7, topology, $4)
  identity = group SUBSEP $2
  if (identity in seen_sample) {
    print "duplicate CDRA caller-compiled sample at line " NR > "/dev/stderr"
    exit 3
  }
  seen_sample[identity] = 1
  signature = $9
  for (field = 11; field <= 38; ++field)
    signature = signature SUBSEP $field
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    comparison[group] = $1
    side[group] = $4
    workload[group] = $6
    scale[group] = $7
    topology_name[group] = topology
    variant[group] = $8
    invariant[group] = signature
    stable[group] = 1
    operations[group] = $9
    leaves[group] = $11
    segments[group] = $12
    compile_calls[group] = $13
    replay_calls[group] = $14
    dynamic_calls[group] = $15
    reject_calls[group] = $16
    plans[group] = $17
    envelope[group] = $18
    fallback[group] = $19
    preflight[group] = $20
    commit[group] = $21
    ownership[group] = $22
    release_parent[group] = $23
    splits[group] = $24
    coalesces[group] = $25
    program_bytes[group] = $26
    lease_bytes[group] = $27
    allocator_bytes[group] = $28
    builder_bytes[group] = $29
    constructors[group] = $30
    copies[group] = $31
    destructors[group] = $32
    address_failures[group] = $33
    value_failures[group] = $34
    rejection_mutations[group] = $35
    recovery[group] = $36
    checksum[group] = $37
    boundaries[group] = $38
  } else if (signature != invariant[group]) stable[group] = 0
  position = ++sample_count[group]
  observations[observation_key("time", group, position)] = ($10 + 0) / ($9 + 0)
}
END {
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }
  print "comparison", "side", "workload", "scale", "topology", "variant",
        "samples", "median_ns_per_operation", "p95_ns_per_operation",
        "mad_ns_per_operation", "noise_percent", "operations", "leaf_count",
        "segment_count", "compile_calls", "replay_calls", "dynamic_calls",
        "reject_calls", "plan_attempts", "envelope_visited_nodes",
        "fallback_visited_nodes", "claim_preflight_nodes",
        "claim_commit_nodes", "ownership_validation_nodes",
        "release_parent_nodes", "split_operations", "coalesce_operations",
        "program_bytes", "lease_bytes", "allocator_bytes", "builder_bytes",
        "operation_constructors", "operation_copy_moves",
        "operation_destructors", "stable_address_failures",
        "live_value_failures", "rejection_mutations", "full_recovery",
        "timer_boundaries", "status" > summary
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

    expected_leaves = scale[group] == "cache" ? 129 : 1025
    is_builder = workload[group] == "builder"
    is_reject = workload[group] == "reject"
    is_chain = workload[group] == "chain"
    is_compiled = variant[group] ~ /^(compiled|first|builder_compiled|reject_compiled)_/
    expected_constructors = is_builder ? 17 * operations[group] : 0
    status = "pass"
    if (!stable[group] || count < expected_samples ||
        (test_samples != 0 && count != test_samples) ||
        leaves[group] != expected_leaves ||
        segments[group] != (is_chain ? 1 : 2) ||
        allocator_bytes[group] != (is_chain ? allocator_bytes[group] : 224) ||
        (!is_chain && builder_bytes[group] != 216) ||
        constructors[group] != expected_constructors ||
        destructors[group] != expected_constructors || copies[group] != 0 ||
        address_failures[group] != 0 || value_failures[group] != 0 ||
        rejection_mutations[group] != 0 || recovery[group] != 1 ||
        boundaries[group] != 2 ||
        (is_compiled && program_bytes[group] != 96) ||
        (!is_compiled && program_bytes[group] != 0) ||
        (is_reject && reject_calls[group] != operations[group]) ||
        (!is_reject && reject_calls[group] != 0) ||
        (variant[group] ~ /^(compiled|builder_compiled|reject_compiled)_/ &&
         replay_calls[group] != operations[group]) ||
        (variant[group] ~ /^first_/ &&
         (replay_calls[group] != operations[group] ||
          compile_calls[group] != operations[group])) ||
        (variant[group] ~ /^(dynamic|exact|region|builder_dynamic|reject_dynamic|chain)_/ &&
         dynamic_calls[group] != operations[group]))
      status = "fail"
    if (status == "fail") correctness_failure = 1
    print comparison[group], side[group], workload[group], scale[group],
          topology_name[group], variant[group], count,
          sprintf("%.6f", median_time[group]), sprintf("%.6f", p95),
          sprintf("%.6f", mad), sprintf("%.3f", noise[group]),
          operations[group], leaves[group], segments[group], compile_calls[group],
          replay_calls[group], dynamic_calls[group], reject_calls[group],
          plans[group], envelope[group], fallback[group], preflight[group],
          commit[group], ownership[group], release_parent[group], splits[group],
          coalesces[group], program_bytes[group], lease_bytes[group],
          allocator_bytes[group], builder_bytes[group], constructors[group],
          copies[group], destructors[group], address_failures[group],
          value_failures[group], rejection_mutations[group], recovery[group],
          boundaries[group], status >> summary
  }

  split("hot_compiled_dynamic exact_compiled_exact first_compiled_dynamic builder_compiled_dynamic reject_compiled_dynamic isolation_dynamic isolation_exact isolation_builder isolation_region context_chain", names, " ")
  split("cache standard", scales, " ")
  split("packed frontier", topologies, " ")
  if (test_matrix)
    for (n = 1; n <= 10; ++n)
      for (s = 1; s <= 2; ++s)
        for (t = 1; t <= 2; ++t)
          require_comparison(names[n], scales[s], topologies[t])
  for (n = 1; n <= 10; ++n)
    for (s = 1; s <= 2; ++s)
      for (t = 1; t <= 2; ++t)
        emit_comparison(names[n], scales[s], topologies[t])

  for (s = 1; s <= 2; ++s)
    for (t = 1; t <= 2; ++t) {
      topo = topologies[t]
      a = group_key("hot_compiled_dynamic", scales[s], topo, "A")
      b = group_key("hot_compiled_dynamic", scales[s], topo, "B")
      if (a in plans && b in plans &&
          (plans[a] != 0 || plans[b] != operations[b] ||
           envelope[a] + fallback[a] + preflight[a] + commit[a] >= \
             envelope[b] + fallback[b] + preflight[b] + commit[b] ||
           ownership[a] != ownership[b] || release_parent[a] != release_parent[b]))
        work_failure = 1
      a = group_key("exact_compiled_exact", scales[s], topo, "A")
      b = group_key("exact_compiled_exact", scales[s], topo, "B")
      if (a in plans && b in plans &&
          (plans[a] != 0 || plans[b] != 0 ||
           preflight[a] + commit[a] >= preflight[b] + commit[b] ||
           ownership[a] != ownership[b] || release_parent[a] != release_parent[b]))
        work_failure = 1
      a = group_key("builder_compiled_dynamic", scales[s], topo, "A")
      b = group_key("builder_compiled_dynamic", scales[s], topo, "B")
      if (a in plans && b in plans &&
          (plans[a] != 0 || plans[b] != operations[b])) work_failure = 1
    }

  expected_groups = test_matrix ? 80 : group_count
  expected_comparisons = test_matrix ? 40 : int(group_count / 2)
  expected_decisive = test_matrix ? 36 : decisive_comparisons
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
  print "work_reduction", work_status,
        work_failure ? "precommitted work mismatch" : "planning and repeated root walks removed" >> assessment
  print "timing", timing_status,
        eligible_comparisons "/" expected_decisive " decisive comparisons" >> assessment
  print "campaign", campaign_status, "precommitted retain gate" >> assessment
  if (matrix_status == "fail" || correctness_failure || work_failure) exit 3
}
' "$raw"
