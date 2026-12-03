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
test_samples=${CDRA_HET_TEST_SAMPLES:-0}
test_matrix=${CDRA_HET_TEST_MATRIX:-1}
case "$test_samples" in
  *[!0-9]*|'') echo "CDRA_HET_TEST_SAMPLES must be an integer" >&2; exit 2 ;;
esac
case "$test_matrix" in
  0|1) ;;
  *) echo "CDRA_HET_TEST_MATRIX must be 0 or 1" >&2; exit 2 ;;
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
function group_key(name, recipe, occupancy, reuse, topology, side) {
  return name "|" recipe "|" occupancy "|" reuse "|" topology "|" side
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
function decisive(name, reuse) {
  return name == "phase_reenter" || name == "isolation_bump_reenter" || \
         (name == "phase_bump" && reuse == 16)
}
function expected_variant(name, side, topology) {
  if (name == "phase_reenter")
    return (side == "A" ? "typed_phase_" : "typed_reenter_") topology
  if (name == "phase_bump")
    return (side == "A" ? "typed_phase_" : "bump_phase_") topology
  if (name == "reenter_bump")
    return (side == "A" ? "typed_reenter_" : "bump_reenter_") topology
  if (name == "isolation_bump_reenter") return "bump_reenter_" topology
  return ""
}
function emit_comparison(name, recipe_name, occupancy_name, reuse_value,
                         topology_name, a, b, ratio, difference, tax,
                         status, is_decisive) {
  a = group_key(name, recipe_name, occupancy_name, reuse_value, topology_name, "A")
  b = group_key(name, recipe_name, occupancy_name, reuse_value, topology_name, "B")
  if (!(a in median_time) || !(b in median_time)) return
  ratio = median_time[a] / median_time[b]
  difference = median_time[a] - median_time[b]
  tax = difference / (objects[a] * reuse_value)
  is_decisive = decisive(name, reuse_value)
  status = is_decisive ? "below_gate" : "context"
  if (is_decisive && (noise[a] > 5 || noise[b] > 5)) status = "noisy"
  else if (name == "phase_reenter" && reuse_value == 1 && ratio <= 1.20)
    status = "eligible"
  else if (name == "phase_reenter" && reuse_value == 4 &&
           ratio <= 0.90 && difference <= -150) status = "eligible"
  else if (name == "phase_reenter" && reuse_value == 16 &&
           ratio <= 0.80 && difference <= -750) status = "eligible"
  else if (name == "phase_bump" && reuse_value == 16 &&
           ratio <= 1.75 && tax <= 5) status = "eligible"
  else if (name == "isolation_bump_reenter" &&
           ratio <= 1.05 && difference <= 20) status = "eligible"
  print name, recipe_name, occupancy_name, reuse_value, topology_name,
        variant[a], variant[b], sprintf("%.6f", median_time[a]),
        sprintf("%.6f", median_time[b]), sprintf("%.6f", ratio),
        sprintf("%.6f", difference), sprintf("%.6f", tax),
        sprintf("%.3f", noise[a]), sprintf("%.3f", noise[b]), status \
        >> comparisons
  ++emitted_comparisons
  if (is_decisive) {
    ++decisive_comparisons
    if (status == "eligible") ++eligible_comparisons
  }
}
NR == 1 {
  expected = "comparison\tpair\tposition\tside\tschema\trecipe\toccupancy\t" \
             "reuse\tvariant\toperations\telapsed_ns\tgroup_count\t" \
             "object_count\tobject_bytes\tpayload_bytes\t" \
             "alignment_padding_bytes\trequired_alignment\treserved_leaves\t" \
             "inner_cycles\tallocation_calls\trelease_calls\trecycle_calls\t" \
             "peak_reserved_bytes\tpeak_live_bytes\treserved_per_live_milli\t" \
             "acquire_searches\tvisited_nodes\texact_claim_attempts\t" \
             "ownership_validation_nodes\trelease_parent_nodes\t" \
             "split_operations\tcoalesce_operations\tallocator_bytes\t" \
             "region_bytes\ttyped_state_bytes\tview_bytes\tbump_bytes\t" \
             "constructors\tcopy_moves\tdestructors\tstable_address_failures\t" \
             "live_value_failures\tglobal_mutation_failures\tfull_recovery\t" \
             "checksum\ttimer_boundaries"
  if ($0 != expected) {
    print "unexpected CDRA heterogeneous-phase raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  expected_position = ($2 + 0) % 2 ? "AB" : "BA"
  topology = topology_of($9)
  if (NF != 46 || $5 != "cdra-heterogeneous-phase-v1" ||
      ($6 != "dense" && $6 != "padded") ||
      ($7 != "half" && $7 != "high") ||
      ($8 != 1 && $8 != 4 && $8 != 16) ||
      ($4 != "A" && $4 != "B") || $2 + 0 <= 0 || $3 != expected_position ||
      $9 != expected_variant($1, $4, topology) ||
      $10 + 0 <= 0 || $11 + 0 <= 0) {
    print "invalid CDRA heterogeneous-phase row at line " NR > "/dev/stderr"
    exit 3
  }
  group = group_key($1, $6, $7, $8, topology, $4)
  identity = group SUBSEP $2
  if (identity in seen_sample) {
    print "duplicate CDRA heterogeneous-phase sample at line " NR > "/dev/stderr"
    exit 3
  }
  seen_sample[identity] = 1
  signature = $10
  for (field = 12; field <= 46; ++field)
    signature = signature SUBSEP $field
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    comparison[group] = $1
    side[group] = $4
    recipe[group] = $6
    occupancy[group] = $7
    reuse[group] = $8 + 0
    topology_name[group] = topology
    variant[group] = $9
    invariant[group] = signature
    stable[group] = 1
    operations[group] = $10 + 0
    groups_reported[group] = $12 + 0
    objects[group] = $13 + 0
    object_bytes[group] = $14 + 0
    payload[group] = $15 + 0
    padding[group] = $16 + 0
    alignment[group] = $17 + 0
    leaves[group] = $18 + 0
    inner[group] = $19 + 0
    allocations[group] = $20 + 0
    releases[group] = $21 + 0
    recycles[group] = $22 + 0
    reserved[group] = $23 + 0
    live[group] = $24 + 0
    ratio_milli[group] = $25 + 0
    searches[group] = $26 + 0
    exact_claims[group] = $28 + 0
    ownership[group] = $29 + 0
    allocator_bytes[group] = $33 + 0
    region_bytes[group] = $34 + 0
    phase_bytes[group] = $35 + 0
    view_bytes[group] = $36 + 0
    bump_bytes[group] = $37 + 0
    constructors[group] = $38 + 0
    copies[group] = $39 + 0
    destructors[group] = $40 + 0
    address_failures[group] = $41 + 0
    value_failures[group] = $42 + 0
    mutation_failures[group] = $43 + 0
    recovery[group] = $44 + 0
    boundaries[group] = $46 + 0
  } else if (signature != invariant[group]) stable[group] = 0
  position = ++sample_count[group]
  observations[observation_key("time", group, position)] = \
      ($11 + 0) / ($10 + 0)
}
END {
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }
  print "comparison", "side", "recipe", "occupancy", "reuse", "topology",
        "variant", "samples", "median_ns_per_phase", "p95_ns_per_phase",
        "mad_ns_per_phase", "noise_percent", "operations", "group_count",
        "object_count", "object_bytes", "payload_bytes", "padding_bytes",
        "reserved_bytes", "reserved_per_live_milli", "allocation_calls",
        "release_calls", "recycle_calls", "constructors", "copy_moves",
        "destructors", "typed_state_bytes", "view_bytes", "bump_bytes",
        "status" > summary
  print "comparison", "recipe", "occupancy", "reuse", "topology",
        "candidate", "baseline", "candidate_ns", "baseline_ns", "ratio",
        "difference_ns", "typed_tax_ns_per_object", "candidate_noise_percent",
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

    scale = reserved[group] / 4096
    expected_groups = recipe[group] == "dense" ? 3 : 16 * scale + \
        (occupancy[group] == "high" ? 1 : 0)
    expected_objects = recipe[group] == "dense" \
        ? (occupancy[group] == "half" ? 26 : 45) * scale \
        : (occupancy[group] == "half" ? 16 : 34) * scale
    expected_object_bytes = recipe[group] == "dense" \
        ? (occupancy[group] == "half" ? 2048 : 3200) * scale \
        : (occupancy[group] == "half" ? 1088 : 2240) * scale
    expected_payload = (occupancy[group] == "half" ? 2048 : 3200) * scale
    expected_padding = recipe[group] == "padded" ? 960 * scale : 0
    expected_ratio = int(reserved[group] * 1000 / expected_object_bytes)
    is_typed = variant[group] ~ /^typed_/
    is_retained = variant[group] ~ /_phase_/
    expected_allocations = is_retained ? operations[group] : inner[group]
    expected_recycles = is_retained ? inner[group] : 0
    expected_lifetimes = inner[group] * objects[group]
    status = "pass"
    if (!stable[group] || count < expected_samples ||
        (test_samples != 0 && count != test_samples) ||
        groups_reported[group] != expected_groups ||
        objects[group] != expected_objects ||
        object_bytes[group] != expected_object_bytes ||
        payload[group] != expected_payload || padding[group] != expected_padding ||
        alignment[group] != (recipe[group] == "padded" ? 128 : 8) ||
        leaves[group] != 1 || reserved[group] != 4096 * scale ||
        live[group] != expected_object_bytes ||
        ratio_milli[group] != expected_ratio || inner[group] != operations[group] * reuse[group] ||
        allocations[group] != expected_allocations ||
        releases[group] != expected_allocations || recycles[group] != expected_recycles ||
        searches[group] != expected_allocations || exact_claims[group] != 0 ||
        allocator_bytes[group] != 224 || region_bytes[group] != 64 ||
        phase_bytes[group] != (is_typed ? 96 : 0) ||
        view_bytes[group] != (is_typed ? 16 : 0) ||
        bump_bytes[group] != (is_typed ? 0 : 24) ||
        constructors[group] != expected_lifetimes ||
        destructors[group] != expected_lifetimes || copies[group] != 0 ||
        address_failures[group] != 0 || value_failures[group] != 0 ||
        mutation_failures[group] != 0 || recovery[group] != 1 ||
        boundaries[group] != 2 || ownership[group] <= 0)
      status = "fail"
    if (status == "fail") correctness_failure = 1
    print comparison[group], side[group], recipe[group], occupancy[group],
          reuse[group], topology_name[group], variant[group], count,
          sprintf("%.6f", median_time[group]), sprintf("%.6f", p95),
          sprintf("%.6f", mad), sprintf("%.3f", noise[group]),
          operations[group], groups_reported[group], objects[group],
          object_bytes[group], payload[group], padding[group], reserved[group],
          ratio_milli[group], allocations[group], releases[group], recycles[group],
          constructors[group], copies[group], destructors[group],
          phase_bytes[group], view_bytes[group], bump_bytes[group], status >> summary
  }

  for (group_index = 1; group_index <= group_count; ++group_index) {
    group = groups[group_index]
    if (side[group] != "A") continue
    emit_comparison(comparison[group], recipe[group], occupancy[group],
                    reuse[group], topology_name[group])
  }

  expected_groups_total = test_matrix ? 152 : group_count
  expected_comparisons = test_matrix ? 76 : emitted_comparisons
  expected_decisive = test_matrix ? 36 : decisive_comparisons
  decision = correctness_failure || group_count != expected_groups_total ||
             emitted_comparisons != expected_comparisons ||
             decisive_comparisons != expected_decisive ||
             eligible_comparisons != decisive_comparisons ? "stop" : "retain"
  print "metric", "value" > assessment
  print "group_count", group_count >> assessment
  print "comparison_count", emitted_comparisons >> assessment
  print "decisive_comparisons", decisive_comparisons >> assessment
  print "eligible_comparisons", eligible_comparisons >> assessment
  print "correctness", correctness_failure ? "fail" : "pass" >> assessment
  print "decision", decision >> assessment
  if (decision != "retain") exit 4
}
' "$raw"
