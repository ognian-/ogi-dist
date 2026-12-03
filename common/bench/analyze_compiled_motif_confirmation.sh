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
test_samples=${COMPILED_MOTIF_CONFIRMATION_TEST_SAMPLES:-0}
test_matrix=${COMPILED_MOTIF_CONFIRMATION_TEST_MATRIX:-1}
case "$test_samples" in
  *[!0-9]*|'') echo "COMPILED_MOTIF_CONFIRMATION_TEST_SAMPLES must be an integer" >&2; exit 2 ;;
esac
case "$test_matrix" in
  0|1) ;;
  *) echo "COMPILED_MOTIF_CONFIRMATION_TEST_MATRIX must be 0 or 1" >&2; exit 2 ;;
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
function bucket_key(group, round) { return group "|" round }
function observation_key(metric, bucket, position) {
  return metric SUBSEP bucket SUBSEP position
}
function sort_observations(metric, bucket, count, i, j, temporary) {
  for (i = 2; i <= count; ++i) {
    temporary = observations[observation_key(metric, bucket, i)]
    j = i - 1
    while (j >= 1 && \
           observations[observation_key(metric, bucket, j)] > temporary) {
      observations[observation_key(metric, bucket, j + 1)] = observations[observation_key(metric, bucket, j)]
      --j
    }
    observations[observation_key(metric, bucket, j + 1)] = temporary
  }
}
function median(metric, bucket, count, middle) {
  middle = int(count / 2)
  if (count % 2)
    return observations[observation_key(metric, bucket, middle + 1)]
  return (observations[observation_key(metric, bucket, middle)] + \
          observations[observation_key(metric, bucket, middle + 1)]) / 2
}
function calculate(metric, bucket, count, prefix, sample, value) {
  sort_observations(metric, bucket, count)
  value = median(metric, bucket, count)
  calculated[prefix "|median"] = value
  for (sample = 1; sample <= count; ++sample)
    observations[observation_key(metric "-deviation", bucket, sample)] = abs(observations[observation_key(metric, bucket, sample)] - value)
  sort_observations(metric "-deviation", bucket, count)
  calculated[prefix "|mad"] = median(metric "-deviation", bucket, count)
  calculated[prefix "|noise"] = value == 0 ? 0 : calculated[prefix "|mad"] * 100 / value
}
function decisive(name) {
  return name == "motif_direct" || name == "motif_bump" || \
         name == "motif_recipe" || name == "isolation_manual_direct"
}
function expected_variant(name, side) {
  if (name == "motif_direct")
    return side == "A" ? "motif_retained" : "manual_direct"
  if (name == "motif_bump")
    return side == "A" ? "motif_retained" : "manual_bump"
  if (name == "motif_recipe")
    return side == "A" ? "motif_retained" : "recipe_retained"
  if (name == "motif_rebind")
    return side == "A" ? "motif_retained" : "motif_rebind"
  if (name == "isolation_manual_direct") return "manual_direct"
  return ""
}
function eligible_for_gate(name, recipe_name, caller_bytes,
                           ratio, difference, tax) {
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
  if (name == "isolation_manual_direct")
    return ratio <= 1.05 && difference <= 20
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
  if (is_decisive && (stability[a] != "pass" || stability[b] != "pass"))
    status = stability[a] != "pass" ? stability[a] : stability[b]
  else if (is_decisive && \
           eligible_for_gate(name, recipe_name, caller[a],
                             ratio, difference, tax))
    status = "eligible"
  if (operations[a] != operations[b] || objects[a] != objects[b] || \
      required[a] != required[b] || checksum[a] != checksum[b])
    correctness_failure = 1
  print name, recipe_name, occupancy_name, reuse_value, variant[a], variant[b],
        sprintf("%.6f", median_time[a]), sprintf("%.6f", median_time[b]),
        sprintf("%.6f", ratio), sprintf("%.6f", difference),
        sprintf("%.6f", tax), sprintf("%.3f", pooled_noise[a]),
        sprintf("%.3f", pooled_noise[b]), sprintf("%.3f", max_round_noise[a]),
        sprintf("%.3f", max_round_noise[b]), sprintf("%.3f", round_drift[a]),
        sprintf("%.3f", round_drift[b]), stability[a], stability[b],
        status >> comparisons
  ++emitted_comparisons
  if (is_decisive) {
    ++decisive_comparisons
    if (status == "eligible") ++eligible_comparisons
  }
}
NR == 1 {
  expected = "comparison\tround\tpair\tposition\tside\trequested_cpu\tfrequency_before_khz\tfrequency_after_khz\tschema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\tsegment_count\tgroup_count\trepeat_blocks\tobject_count\tobject_bytes\trequired_bytes\tpadding_bytes\trequired_alignment\tcaller_bytes\tinner_generations\tbind_calls\tunbind_calls\trecycle_calls\ttyped_accesses\tmotif_iterations\ttransaction_calls\tclosure_calls\tstate_commits\ttyped_state_bytes\taccess_bytes\tgroup_view_bytes\tmotif_view_bytes\tborrowed_region_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\tstable_address_failures\tlive_value_failures\tguard_failures\tchecksum\ttimer_boundaries\tcpu_start\tcpu_end\tvoluntary_context_switches\tinvoluntary_context_switches\tcalibration_ticks\tcalibration_ns"
  if ($0 != expected) {
    print "unexpected compiled-motif-confirmation raw header" > "/dev/stderr"
    fatal = 1
    exit 3
  }
  next
}
{
  expected_round = ($3 + 0) <= 15 ? 1 : 2
  expected_position = ($3 + 0) % 2 ? "AB" : "BA"
  valid_shape = ($1 == "motif_direct" || $1 == "motif_rebind" || \
       (($1 == "motif_bump" || $1 == "motif_recipe") && $12 == 16) || \
       ($1 == "isolation_manual_direct" && $11 == "high" && $12 == 4))
  if (NF != 53 || $9 != "compiled-motif-confirmation-v2" || \
      ($10 != "dense" && $10 != "padded") || \
      ($11 != "half" && $11 != "high") || \
      ($12 != 1 && $12 != 4 && $12 != 16) || !valid_shape || \
      ($5 != "A" && $5 != "B") || ($2 != 1 && $2 != 2) || \
      $3 + 0 <= 0 || $3 + 0 > 30 || $2 != expected_round || \
      $4 != expected_position || \
      $13 != expected_variant($1, $5) || $14 + 0 <= 0 || $15 + 0 <= 0) {
    print "invalid compiled-motif-confirmation row at line " NR > "/dev/stderr"
    fatal = 1
    exit 3
  }
  group = group_key($1, $10, $11, $12, $5)
  identity = group SUBSEP $3
  if (identity in seen_sample) {
    print "duplicate compiled-motif-confirmation sample at line " NR > "/dev/stderr"
    fatal = 1
    exit 3
  }
  seen_sample[identity] = 1
  signature = $14
  for (field = 16; field <= 47; ++field)
    signature = signature SUBSEP $field
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    comparison[group] = $1; side[group] = $5; recipe[group] = $10
    occupancy[group] = $11; reuse[group] = $12 + 0; variant[group] = $13
    invariant[group] = signature; stable[group] = 1; operations[group] = $14 + 0
    segments[group] = $16 + 0; groups_reported[group] = $17 + 0
    repeat_blocks[group] = $18 + 0; objects[group] = $19 + 0
    object_bytes[group] = $20 + 0; required[group] = $21 + 0
    padding[group] = $22 + 0; alignment[group] = $23 + 0
    caller[group] = $24 + 0; inner[group] = $25 + 0
    binds[group] = $26 + 0; unbinds[group] = $27 + 0
    recycles[group] = $28 + 0; typed_accesses[group] = $29 + 0
    motif_iterations[group] = $30 + 0; transaction_calls[group] = $31 + 0
    closure_calls[group] = $32 + 0; commits[group] = $33 + 0
    phase_bytes[group] = $34 + 0; access_bytes[group] = $35 + 0
    group_view_bytes[group] = $36 + 0; motif_view_bytes[group] = $37 + 0
    borrowed_bytes[group] = $38 + 0; bump_bytes[group] = $39 + 0
    constructors[group] = $40 + 0; copies[group] = $41 + 0
    destructors[group] = $42 + 0; address_failures[group] = $43 + 0
    value_failures[group] = $44 + 0; guard_failures[group] = $45 + 0
    checksum[group] = $46 + 0; boundaries[group] = $47 + 0
    minimum_elapsed[group] = $15 + 0
    frequency_min[group] = $7 + 0
    frequency_max[group] = $7 + 0
  } else if (signature != invariant[group]) {
    stable[group] = 0
  }
  if ($15 + 0 < minimum_elapsed[group]) minimum_elapsed[group] = $15 + 0
  if ($7 + 0 < frequency_min[group]) frequency_min[group] = $7 + 0
  if ($8 + 0 < frequency_min[group]) frequency_min[group] = $8 + 0
  if ($7 + 0 > frequency_max[group]) frequency_max[group] = $7 + 0
  if ($8 + 0 > frequency_max[group]) frequency_max[group] = $8 + 0
  if ($6 + 0 < 0 || $7 + 0 <= 0 || $8 + 0 <= 0 ||
      $48 + 0 != $6 + 0 || $49 + 0 != $6 + 0 ||
      $52 + 0 <= 0 || $53 + 0 <= 0 || $15 + 0 < 10000000)
    acquisition_failure = 1
  round = $2 + 0
  position = ++sample_count[group]
  round_position = ++round_count[group SUBSEP round]
  time_value = ($15 + 0) / ($14 + 0)
  calibration_value = ($52 + 0) / ($53 + 0)
  observations[observation_key("time", group, position)] = time_value
  observations[observation_key("time", bucket_key(group, round),
                               round_position)] = time_value
  observations[observation_key("calibration", group, position)] = calibration_value
  observations[observation_key("calibration", bucket_key(group, round),
                               round_position)] = calibration_value
  voluntary[group] += $50 + 0
  if ($51 + 0 > 0) ++involuntary_samples[group SUBSEP round]
  if ($51 + 0 > max_involuntary[group]) max_involuntary[group] = $51 + 0
}
END {
  if (fatal) exit 3
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }
  print "comparison", "side", "recipe", "occupancy", "reuse", "variant",
        "samples", "median_ns_per_phase", "p95_ns_per_phase",
        "mad_ns_per_phase", "noise_percent", "round1_median_ns_per_phase",
        "round1_noise_percent", "round2_median_ns_per_phase",
        "round2_noise_percent", "round_drift_percent",
        "frequency_min_khz", "frequency_max_khz",
        "calibration_noise_percent", "max_round_calibration_noise_percent",
        "calibration_round_drift_percent",
        "voluntary_context_switches", "round1_involuntary_samples",
        "round2_involuntary_samples", "max_involuntary_context_switches",
        "minimum_elapsed_ns", "operations", "segment_count", "group_count",
        "repeat_blocks", "object_count", "object_bytes", "required_bytes",
        "padding_bytes", "caller_bytes", "required_per_live_milli",
        "bind_calls", "unbind_calls", "recycle_calls", "typed_accesses",
        "motif_iterations", "transaction_calls", "closure_calls",
        "state_commits", "constructors", "copy_moves", "destructors",
        "typed_state_bytes", "access_bytes", "group_view_bytes",
        "motif_view_bytes", "borrowed_region_bytes", "bump_bytes",
        "status" > summary
  print "comparison", "recipe", "occupancy", "reuse", "candidate",
        "baseline", "candidate_ns", "baseline_ns", "ratio", "difference_ns",
        "typed_tax_ns_per_object", "candidate_noise_percent",
        "baseline_noise_percent", "candidate_max_round_noise_percent",
        "baseline_max_round_noise_percent", "candidate_round_drift_percent",
        "baseline_round_drift_percent", "candidate_stability",
        "baseline_stability", "status" > comparisons

  expected_samples = test_samples != 0 ? test_samples : 15
  for (group_index = 1; group_index <= group_count; ++group_index) {
    group = groups[group_index]
    count = sample_count[group]
    calculate("time", group, count, "time|" group)
    median_time[group] = calculated["time|" group "|median"]
    pooled_mad = calculated["time|" group "|mad"]
    pooled_noise[group] = calculated["time|" group "|noise"]
    p95_index = int(count * 0.95)
    if (p95_index < count * 0.95) ++p95_index
    if (p95_index < 1) p95_index = 1
    p95 = observations[observation_key("time", group, p95_index)]
    for (round = 1; round <= 2; ++round) {
      round_bucket = bucket_key(group, round)
      round_samples = round_count[group SUBSEP round]
      if (round_samples > 0) {
        calculate("time", round_bucket, round_samples,
                  "round-time|" group "|" round)
        round_median[group SUBSEP round] = calculated["round-time|" group "|" round "|median"]
        round_noise[group SUBSEP round] = calculated["round-time|" group "|" round "|noise"]
        calculate("calibration", round_bucket, round_samples,
                  "round-calibration|" group "|" round)
        round_calibration_median[group SUBSEP round] = calculated["round-calibration|" group "|" round "|median"]
        round_calibration_noise[group SUBSEP round] = calculated["round-calibration|" group "|" round "|noise"]
      }
    }
    calculate("calibration", group, count, "calibration|" group)
    calibration_noise[group] = calculated["calibration|" group "|noise"]
    round_drift[group] = median_time[group] == 0 ? 0 : \
        abs(round_median[group SUBSEP 1] - round_median[group SUBSEP 2]) * \
        100 / median_time[group]
    calibration_median = calculated["calibration|" group "|median"]
    calibration_drift[group] = calibration_median == 0 ? 0 : \
        abs(round_calibration_median[group SUBSEP 1] - \
            round_calibration_median[group SUBSEP 2]) * \
        100 / calibration_median
    max_round_noise[group] = round_noise[group SUBSEP 1]
    if (round_noise[group SUBSEP 2] > max_round_noise[group])
      max_round_noise[group] = round_noise[group SUBSEP 2]
    max_calibration_noise[group] = round_calibration_noise[group SUBSEP 1]
    if (round_calibration_noise[group SUBSEP 2] > max_calibration_noise[group])
      max_calibration_noise[group] = round_calibration_noise[group SUBSEP 2]

    scale = caller[group] / 4096
    high = occupancy[group] == "high"
    expected_groups = recipe[group] == "dense" ? 3 : 16 * scale + high
    expected_segments = recipe[group] == "dense" ? 3 : 1 + high
    expected_repeat_blocks = recipe[group] == "padded" ? 8 * scale : 0
    expected_objects = recipe[group] == "dense" ? \
        (high ? 45 : 26) * scale : (high ? 34 : 16) * scale
    expected_object_bytes = recipe[group] == "dense" ? \
        (high ? 3200 : 2048) * scale : (high ? 2240 : 1088) * scale
    expected_required = (high ? 3200 : 2048) * scale
    expected_padding = recipe[group] == "padded" ? 960 * scale : 0
    expected_ratio = int(expected_required * 1000 / expected_object_bytes)
    is_motif = variant[group] == "motif_retained" || \
               variant[group] == "motif_rebind"
    is_control = variant[group] == "recipe_retained"
    is_compiled = is_motif || is_control
    is_retained = variant[group] == "motif_retained" || is_control
    is_rebind = variant[group] == "motif_rebind"
    expected_binds = is_retained ? operations[group] : \
                     (is_rebind ? inner[group] : 0)
    expected_recycles = is_retained ? inner[group] : 0
    expected_lifetimes = inner[group] * objects[group]
    expected_accesses = is_compiled ? inner[group] * expected_groups : 0
    expected_motif_iterations = is_motif && recipe[group] == "padded" ? \
        inner[group] * expected_repeat_blocks : 0
    expected_transaction_calls = is_compiled ? inner[group] : 0
    status = "pass"
    if (!stable[group] || caller[group] != 4096 * scale || \
        (scale != 1 && scale != 4) || \
        segments[group] != (is_motif ? expected_segments : (is_control ? expected_groups : 0)) || \
        groups_reported[group] != expected_groups || \
        repeat_blocks[group] != (is_motif ? expected_repeat_blocks : 0) || \
        objects[group] != expected_objects || \
        object_bytes[group] != expected_object_bytes || \
        required[group] != expected_required || \
        padding[group] != expected_padding || \
        alignment[group] != (recipe[group] == "padded" ? 128 : 8) || \
        inner[group] != operations[group] * reuse[group] || \
        binds[group] != expected_binds || unbinds[group] != expected_binds || \
        recycles[group] != expected_recycles || \
        typed_accesses[group] != expected_accesses || \
        motif_iterations[group] != expected_motif_iterations || \
        transaction_calls[group] != expected_transaction_calls || \
        closure_calls[group] != expected_transaction_calls || \
        commits[group] != expected_transaction_calls || \
        phase_bytes[group] != (is_compiled ? 24 : 0) || \
        access_bytes[group] != (is_compiled ? 8 : 0) || \
        group_view_bytes[group] != (is_compiled ? 16 : 0) || \
        motif_view_bytes[group] != (is_motif ? 24 : 0) || \
        borrowed_bytes[group] != 32 || \
        bump_bytes[group] != (variant[group] == "manual_bump" ? 24 : 0) || \
        constructors[group] != expected_lifetimes || \
        destructors[group] != expected_lifetimes || copies[group] != 0 || \
        address_failures[group] != 0 || value_failures[group] != 0 || \
        guard_failures[group] != 0 || checksum[group] <= 0 || \
        boundaries[group] != 2 || \
        expected_ratio != int(required[group] * 1000 / object_bytes[group])) {
      status = "fail"
      correctness_failure = 1
    }
    if (count != expected_samples * 2 || \
        round_count[group SUBSEP 1] != expected_samples || \
        round_count[group SUBSEP 2] != expected_samples)
      acquisition_failure = 1
    stability[group] = "pass"
    if (decisive(comparison[group])) {
      if (pooled_noise[group] > 5 || max_round_noise[group] > 5)
        stability[group] = "noisy"
      else if (round_drift[group] > 5)
        stability[group] = "drift"
      else if (voluntary[group] != 0 || \
               involuntary_samples[group SUBSEP 1] * 5 > expected_samples || \
               involuntary_samples[group SUBSEP 2] * 5 > expected_samples || \
               max_involuntary[group] > 1)
        stability[group] = "scheduler"
      else if (calibration_noise[group] > 1 || \
               max_calibration_noise[group] > 1 || \
               calibration_drift[group] > 1)
        stability[group] = "calibration"
    }
    if (stability[group] != "pass") stability_failure = 1
    if (status == "pass" && stability[group] != "pass")
      status = stability[group]
    print comparison[group], side[group], recipe[group], occupancy[group],
          reuse[group], variant[group], count,
          sprintf("%.6f", median_time[group]), sprintf("%.6f", p95),
          sprintf("%.6f", pooled_mad), sprintf("%.3f", pooled_noise[group]),
          sprintf("%.6f", round_median[group SUBSEP 1]),
          sprintf("%.3f", round_noise[group SUBSEP 1]),
          sprintf("%.6f", round_median[group SUBSEP 2]),
          sprintf("%.3f", round_noise[group SUBSEP 2]),
          sprintf("%.3f", round_drift[group]), frequency_min[group],
          frequency_max[group], sprintf("%.3f", calibration_noise[group]),
          sprintf("%.3f", max_calibration_noise[group]),
          sprintf("%.3f", calibration_drift[group]), voluntary[group],
          involuntary_samples[group SUBSEP 1],
          involuntary_samples[group SUBSEP 2], max_involuntary[group],
          minimum_elapsed[group], operations[group], segments[group],
          groups_reported[group], repeat_blocks[group], objects[group],
          object_bytes[group], required[group], padding[group], caller[group],
          expected_ratio, binds[group], unbinds[group], recycles[group],
          typed_accesses[group], motif_iterations[group],
          transaction_calls[group], closure_calls[group], commits[group],
          constructors[group], copies[group], destructors[group],
          phase_bytes[group], access_bytes[group], group_view_bytes[group],
          motif_view_bytes[group], borrowed_bytes[group], bump_bytes[group],
          status >> summary
  }
  for (group_index = 1; group_index <= group_count; ++group_index) {
    group = groups[group_index]
    if (side[group] == "A")
      emit_comparison(comparison[group], recipe[group], occupancy[group],
                      reuse[group])
  }
  expected_groups_total = test_matrix ? 68 : group_count
  expected_comparisons = test_matrix ? 34 : emitted_comparisons
  expected_decisive = test_matrix ? 22 : decisive_comparisons
  if (group_count != expected_groups_total ||
      emitted_comparisons != expected_comparisons ||
      decisive_comparisons != expected_decisive)
    acquisition_failure = 1
  if (acquisition_failure)
    decision = "retry"
  else if (correctness_failure || stability_failure ||
           eligible_comparisons != decisive_comparisons)
    decision = "stop"
  else
    decision = "retain"
  print "metric", "value" > assessment
  print "group_count", group_count >> assessment
  print "comparison_count", emitted_comparisons >> assessment
  print "decisive_comparisons", decisive_comparisons >> assessment
  print "eligible_comparisons", eligible_comparisons >> assessment
  print "acquisition", acquisition_failure ? "invalid" : "valid" >> assessment
  print "correctness", correctness_failure ? "fail" : "pass" >> assessment
  print "stability", stability_failure ? "fail" : "pass" >> assessment
  print "decision", decision >> assessment
  if (decision == "retry") exit 5
  if (decision != "retain") exit 4
}
' "$raw"
