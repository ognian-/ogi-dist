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
test_samples=${COMPILED_MOTIF_TRANSACTION_TEST_SAMPLES:-0}
test_matrix=${COMPILED_MOTIF_TRANSACTION_TEST_MATRIX:-1}
case "$test_samples" in
  *[!0-9]*|'') echo "COMPILED_MOTIF_TRANSACTION_TEST_SAMPLES must be an integer" >&2; exit 2 ;;
esac
case "$test_matrix" in
  0|1) ;;
  *) echo "COMPILED_MOTIF_TRANSACTION_TEST_MATRIX must be 0 or 1" >&2; exit 2 ;;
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
function group_key(name, recipe, occupancy, reuse, side) {
  return name "|" recipe "|" occupancy "|" reuse "|" side
}
function observation_key(metric, group, position) {
  return metric SUBSEP group SUBSEP position
}
function sort_observations(metric, group, count, i, j, temporary) {
  for (i = 2; i <= count; ++i) {
    temporary = observations[observation_key(metric, group, i)]
    j = i - 1
    while (j >= 1 && observations[observation_key(metric, group, j)] > temporary) {
      observations[observation_key(metric, group, j + 1)] = observations[observation_key(metric, group, j)]
      --j
    }
    observations[observation_key(metric, group, j + 1)] = temporary
  }
}
function median(metric, group, count, middle) {
  middle = int(count / 2)
  if (count % 2) return observations[observation_key(metric, group, middle + 1)]
  return (observations[observation_key(metric, group, middle)] + observations[observation_key(metric, group, middle + 1)]) / 2
}
function decisive(name) {
  return name == "motif_direct" || name == "motif_bump" || name == "motif_recipe" || name == "isolation_manual_direct"
}
function expected_variant(name, side) {
  if (name == "motif_direct") return side == "A" ? "motif_retained" : "manual_direct"
  if (name == "motif_bump") return side == "A" ? "motif_retained" : "manual_bump"
  if (name == "motif_recipe") return side == "A" ? "motif_retained" : "recipe_retained"
  if (name == "motif_rebind") return side == "A" ? "motif_retained" : "motif_rebind"
  if (name == "isolation_manual_direct") return "manual_direct"
  return ""
}
function eligible_for_gate(name, recipe_name, caller_bytes, ratio, difference, tax) {
  if (name == "motif_direct") {
    if (recipe_name == "dense") return ratio <= 1.10 && tax <= 0.15
    if (caller_bytes == 4096) return ratio <= 1.15 && tax <= 0.25
    return ratio <= 1.05 && tax <= 0.10
  }
  if (name == "motif_bump") {
    if (recipe_name == "dense") return ratio <= 1.05 && tax <= 0.10
    if (caller_bytes == 4096) return ratio <= 1.10 && tax <= 0.25
    return ratio <= 1.05 && tax <= 0.10
  }
  if (name == "motif_recipe") {
    if (recipe_name == "dense") return ratio <= 1.05 && tax <= 0.05
    if (caller_bytes == 4096) return ratio <= 1.05 && tax <= 0.10
    return ratio <= 0.95 && tax <= -0.05
  }
  if (name == "isolation_manual_direct") return ratio <= 1.05 && difference <= 20
  return 0
}
function emit_comparison(name, recipe_name, occupancy_name, reuse_value,
                         a, b, ratio, difference, tax, status, is_decisive) {
  a = group_key(name, recipe_name, occupancy_name, reuse_value, "A")
  b = group_key(name, recipe_name, occupancy_name, reuse_value, "B")
  if (!(a in median_time) || !(b in median_time)) return
  ratio = median_time[a] / median_time[b]
  difference = median_time[a] - median_time[b]
  tax = difference / (objects[a] * reuse_value)
  is_decisive = decisive(name)
  status = is_decisive ? "below_gate" : "context"
  if (is_decisive && (noise[a] > 5 || noise[b] > 5)) status = "noisy"
  else if (is_decisive && eligible_for_gate(name, recipe_name, caller[a], ratio, difference, tax)) status = "eligible"
  if (operations[a] != operations[b] || objects[a] != objects[b] || required[a] != required[b] || checksum[a] != checksum[b]) correctness_failure = 1
  print name, recipe_name, occupancy_name, reuse_value, variant[a], variant[b],
        sprintf("%.6f", median_time[a]), sprintf("%.6f", median_time[b]),
        sprintf("%.6f", ratio), sprintf("%.6f", difference), sprintf("%.6f", tax),
        sprintf("%.3f", noise[a]), sprintf("%.3f", noise[b]), status >> comparisons
  ++emitted_comparisons
  if (is_decisive) {
    ++decisive_comparisons
    if (status == "eligible") ++eligible_comparisons
  }
}
NR == 1 {
  expected = "comparison\tpair\tposition\tside\tschema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\tsegment_count\tgroup_count\trepeat_blocks\tobject_count\tobject_bytes\trequired_bytes\tpadding_bytes\trequired_alignment\tcaller_bytes\tinner_generations\tbind_calls\tunbind_calls\trecycle_calls\ttyped_accesses\tmotif_iterations\ttransaction_calls\tclosure_calls\tstate_commits\ttyped_state_bytes\taccess_bytes\tgroup_view_bytes\tmotif_view_bytes\tborrowed_region_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\tstable_address_failures\tlive_value_failures\tguard_failures\tchecksum\ttimer_boundaries"
  if ($0 != expected) {
    print "unexpected compiled-motif-transaction raw header" > "/dev/stderr"
    exit 3
  }
  next
}
{
  expected_position = ($2 + 0) % 2 ? "AB" : "BA"
  valid_shape = ($1 == "motif_direct" || $1 == "motif_rebind" || (($1 == "motif_bump" || $1 == "motif_recipe") && $8 == 16) || ($1 == "isolation_manual_direct" && $7 == "high" && $8 == 4))
  if (NF != 43 || $5 != "compiled-motif-transaction-v1" || ($6 != "dense" && $6 != "padded") || ($7 != "half" && $7 != "high") || ($8 != 1 && $8 != 4 && $8 != 16) || !valid_shape || ($4 != "A" && $4 != "B") || $2 + 0 <= 0 || $3 != expected_position || $9 != expected_variant($1, $4) || $10 + 0 <= 0 || $11 + 0 <= 0) {
    print "invalid compiled-motif-transaction row at line " NR > "/dev/stderr"
    exit 3
  }
  group = group_key($1, $6, $7, $8, $4)
  identity = group SUBSEP $2
  if (identity in seen_sample) {
    print "duplicate compiled-motif-transaction sample at line " NR > "/dev/stderr"
    exit 3
  }
  seen_sample[identity] = 1
  signature = $10
  for (field = 12; field <= 43; ++field) signature = signature SUBSEP $field
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    comparison[group] = $1; side[group] = $4; recipe[group] = $6
    occupancy[group] = $7; reuse[group] = $8 + 0; variant[group] = $9
    invariant[group] = signature; stable[group] = 1; operations[group] = $10 + 0
    segments[group] = $12 + 0; groups_reported[group] = $13 + 0
    repeat_blocks[group] = $14 + 0; objects[group] = $15 + 0
    object_bytes[group] = $16 + 0; required[group] = $17 + 0
    padding[group] = $18 + 0; alignment[group] = $19 + 0
    caller[group] = $20 + 0; inner[group] = $21 + 0
    binds[group] = $22 + 0; unbinds[group] = $23 + 0; recycles[group] = $24 + 0
    typed_accesses[group] = $25 + 0; motif_iterations[group] = $26 + 0
    transaction_calls[group] = $27 + 0; closure_calls[group] = $28 + 0
    commits[group] = $29 + 0; phase_bytes[group] = $30 + 0
    access_bytes[group] = $31 + 0; group_view_bytes[group] = $32 + 0
    motif_view_bytes[group] = $33 + 0; borrowed_bytes[group] = $34 + 0
    bump_bytes[group] = $35 + 0; constructors[group] = $36 + 0
    copies[group] = $37 + 0; destructors[group] = $38 + 0
    address_failures[group] = $39 + 0; value_failures[group] = $40 + 0
    guard_failures[group] = $41 + 0; checksum[group] = $42 + 0
    boundaries[group] = $43 + 0
  } else if (signature != invariant[group]) stable[group] = 0
  position = ++sample_count[group]
  observations[observation_key("time", group, position)] = ($11 + 0) / ($10 + 0)
}
END {
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }
  print "comparison", "side", "recipe", "occupancy", "reuse", "variant", "samples", "median_ns_per_phase", "p95_ns_per_phase", "mad_ns_per_phase", "noise_percent", "operations", "segment_count", "group_count", "repeat_blocks", "object_count", "object_bytes", "required_bytes", "padding_bytes", "caller_bytes", "required_per_live_milli", "bind_calls", "unbind_calls", "recycle_calls", "typed_accesses", "motif_iterations", "transaction_calls", "closure_calls", "state_commits", "constructors", "copy_moves", "destructors", "typed_state_bytes", "access_bytes", "group_view_bytes", "motif_view_bytes", "borrowed_region_bytes", "bump_bytes", "status" > summary
  print "comparison", "recipe", "occupancy", "reuse", "candidate", "baseline", "candidate_ns", "baseline_ns", "ratio", "difference_ns", "typed_tax_ns_per_object", "candidate_noise_percent", "baseline_noise_percent", "status" > comparisons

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
    for (sample = 1; sample <= count; ++sample) observations[observation_key("deviation", group, sample)] = abs(observations[observation_key("time", group, sample)] - median_time[group])
    sort_observations("deviation", group, count)
    mad = median("deviation", group, count)
    noise[group] = median_time[group] == 0 ? 0 : mad * 100 / median_time[group]

    scale = caller[group] / 4096
    high = occupancy[group] == "high"
    expected_groups = recipe[group] == "dense" ? 3 : 16 * scale + high
    expected_segments = recipe[group] == "dense" ? 3 : 1 + high
    expected_repeat_blocks = recipe[group] == "padded" ? 8 * scale : 0
    expected_objects = recipe[group] == "dense" ? (high ? 45 : 26) * scale : (high ? 34 : 16) * scale
    expected_object_bytes = recipe[group] == "dense" ? (high ? 3200 : 2048) * scale : (high ? 2240 : 1088) * scale
    expected_required = (high ? 3200 : 2048) * scale
    expected_padding = recipe[group] == "padded" ? 960 * scale : 0
    expected_ratio = int(expected_required * 1000 / expected_object_bytes)
    is_motif = variant[group] == "motif_retained" || variant[group] == "motif_rebind"
    is_control = variant[group] == "recipe_retained"
    is_compiled = is_motif || is_control
    is_retained = variant[group] == "motif_retained" || is_control
    is_rebind = variant[group] == "motif_rebind"
    expected_binds = is_retained ? operations[group] : (is_rebind ? inner[group] : 0)
    expected_recycles = is_retained ? inner[group] : 0
    expected_lifetimes = inner[group] * objects[group]
    expected_accesses = is_compiled ? inner[group] * expected_groups : 0
    expected_motif_iterations = is_motif && recipe[group] == "padded" ? inner[group] * expected_repeat_blocks : 0
    expected_transaction_calls = is_compiled ? inner[group] : 0
    status = "pass"
    if (!stable[group] || count < expected_samples || (test_samples != 0 && count != test_samples) || caller[group] != 4096 * scale || (scale != 1 && scale != 4) || segments[group] != (is_motif ? expected_segments : (is_control ? expected_groups : 0)) || groups_reported[group] != expected_groups || repeat_blocks[group] != (is_motif ? expected_repeat_blocks : 0) || objects[group] != expected_objects || object_bytes[group] != expected_object_bytes || required[group] != expected_required || padding[group] != expected_padding || alignment[group] != (recipe[group] == "padded" ? 128 : 8) || inner[group] != operations[group] * reuse[group] || binds[group] != expected_binds || unbinds[group] != expected_binds || recycles[group] != expected_recycles || typed_accesses[group] != expected_accesses || motif_iterations[group] != expected_motif_iterations || transaction_calls[group] != expected_transaction_calls || closure_calls[group] != expected_transaction_calls || commits[group] != expected_transaction_calls || phase_bytes[group] != (is_compiled ? 24 : 0) || access_bytes[group] != (is_compiled ? 8 : 0) || group_view_bytes[group] != (is_compiled ? 16 : 0) || motif_view_bytes[group] != (is_motif ? 24 : 0) || borrowed_bytes[group] != 32 || bump_bytes[group] != (variant[group] == "manual_bump" ? 24 : 0) || constructors[group] != expected_lifetimes || destructors[group] != expected_lifetimes || copies[group] != 0 || address_failures[group] != 0 || value_failures[group] != 0 || guard_failures[group] != 0 || checksum[group] <= 0 || boundaries[group] != 2 || expected_ratio != int(required[group] * 1000 / object_bytes[group])) status = "fail"
    if (status == "fail") correctness_failure = 1
    print comparison[group], side[group], recipe[group], occupancy[group], reuse[group], variant[group], count, sprintf("%.6f", median_time[group]), sprintf("%.6f", p95), sprintf("%.6f", mad), sprintf("%.3f", noise[group]), operations[group], segments[group], groups_reported[group], repeat_blocks[group], objects[group], object_bytes[group], required[group], padding[group], caller[group], expected_ratio, binds[group], unbinds[group], recycles[group], typed_accesses[group], motif_iterations[group], transaction_calls[group], closure_calls[group], commits[group], constructors[group], copies[group], destructors[group], phase_bytes[group], access_bytes[group], group_view_bytes[group], motif_view_bytes[group], borrowed_bytes[group], bump_bytes[group], status >> summary
  }
  for (group_index = 1; group_index <= group_count; ++group_index) {
    group = groups[group_index]
    if (side[group] == "A") emit_comparison(comparison[group], recipe[group], occupancy[group], reuse[group])
  }
  expected_groups_total = test_matrix ? 68 : group_count
  expected_comparisons = test_matrix ? 34 : emitted_comparisons
  expected_decisive = test_matrix ? 22 : decisive_comparisons
  decision = correctness_failure || group_count != expected_groups_total || emitted_comparisons != expected_comparisons || decisive_comparisons != expected_decisive || eligible_comparisons != decisive_comparisons ? "stop" : "retain"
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
