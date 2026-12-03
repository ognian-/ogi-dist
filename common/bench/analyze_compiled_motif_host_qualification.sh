#!/bin/sh
set -eu

if [ "$#" -ne 5 ]; then
  echo "usage: $0 RAW.tsv SUMMARY.tsv COMPARISONS.tsv ASSESSMENT.tsv OCCASION" >&2
  exit 2
fi

raw=$1
summary=$2
comparisons=$3
assessment=$4
expected_occasion=$5
test_samples=${COMPILED_MOTIF_HOST_QUALIFICATION_TEST_SAMPLES:-0}
case "$expected_occasion:$test_samples" in
  *[!0-9:]*|:*|*:) echo "OCCASION and test sample count must be integers" >&2; exit 2 ;;
esac
if [ "$expected_occasion" -lt 1 ] || [ "$expected_occasion" -gt 2 ]; then
  echo "OCCASION must be 1 or 2" >&2
  exit 2
fi
for output in "$summary" "$comparisons" "$assessment"; do
  if [ "$output" = "$raw" ]; then
    echo "analyzer outputs must not overwrite raw input" >&2
    exit 2
  fi
done

awk -F '\t' -v OFS='\t' -v summary="$summary" \
  -v comparisons="$comparisons" -v assessment="$assessment" \
  -v expected_occasion="$expected_occasion" -v test_samples="$test_samples" '
function abs(value) { return value < 0 ? -value : value }
function group_key(geometry, recipe, side) {
  return geometry "|" recipe "|" side
}
function bucket_key(group, round) { return group "|" round }
function observation_key(metric, bucket, position) {
  return metric SUBSEP bucket SUBSEP position
}
function sort_observations(metric, bucket, count, i, j, temporary) {
  for (i = 2; i <= count; ++i) {
    temporary = observations[observation_key(metric, bucket, i)]
    j = i - 1
    while (j >= 1 && observations[observation_key(metric, bucket, j)] > temporary) {
      observations[observation_key(metric, bucket, j + 1)] = observations[observation_key(metric, bucket, j)]
      --j
    }
    observations[observation_key(metric, bucket, j + 1)] = temporary
  }
}
function median(metric, bucket, count, middle) {
  middle = int(count / 2)
  if (count % 2) return observations[observation_key(metric, bucket, middle + 1)]
  return (observations[observation_key(metric, bucket, middle)] + \
          observations[observation_key(metric, bucket, middle + 1)]) / 2
}
function calculate(metric, bucket, count, prefix, sample, value) {
  sort_observations(metric, bucket, count)
  value = median(metric, bucket, count)
  calculated[prefix "|median"] = value
  for (sample = 1; sample <= count; ++sample)
    observations[observation_key(metric "-deviation", bucket, sample)] = \
      abs(observations[observation_key(metric, bucket, sample)] - value)
  sort_observations(metric "-deviation", bucket, count)
  calculated[prefix "|mad"] = median(metric "-deviation", bucket, count)
  calculated[prefix "|noise"] = value == 0 ? 0 : \
    calculated[prefix "|mad"] * 100 / value
}
function emit_comparison(geometry_value, recipe_value, a, b, ratio, difference,
                         status) {
  a = group_key(geometry_value, recipe_value, "A")
  b = group_key(geometry_value, recipe_value, "B")
  if (!(a in median_time) || !(b in median_time)) return
  ratio = median_time[a] / median_time[b]
  if (ratio < 1) ratio = 1 / ratio
  difference = abs(median_time[a] - median_time[b])
  status = "pass"
  if (stability[a] != "pass" || stability[b] != "pass")
    status = stability[a] != "pass" ? stability[a] : stability[b]
  else if (ratio > 1.05 || difference > 20) {
    status = "identity"
    identity_failure = 1
  }
  if (operations[a] != operations[b] || objects[a] != objects[b] || \
      required[a] != required[b] || checksum[a] != checksum[b]) {
    correctness_failure = 1
    status = "correctness"
  }
  print expected_occasion, geometry_value, recipe_value, \
        sprintf("%.6f", median_time[a]), sprintf("%.6f", median_time[b]), \
        sprintf("%.6f", ratio), sprintf("%.6f", difference), \
        sprintf("%.3f", pooled_noise[a]), sprintf("%.3f", pooled_noise[b]), \
        sprintf("%.3f", round_drift[a]), sprintf("%.3f", round_drift[b]), \
        stability[a], stability[b], status >> comparisons
  ++emitted_comparisons
}
NR == 1 {
  expected = "occasion\tgeometry\tround\tpair\tposition\tside\t" \
    "requested_cpu\tfrequency_before_khz\tfrequency_after_khz\t" \
    "schema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\t" \
    "segment_count\tgroup_count\trepeat_blocks\tobject_count\tobject_bytes\t" \
    "required_bytes\tpadding_bytes\trequired_alignment\tcaller_bytes\t" \
    "inner_generations\tbind_calls\tunbind_calls\trecycle_calls\t" \
    "typed_accesses\tmotif_iterations\ttransaction_calls\tclosure_calls\t" \
    "state_commits\ttyped_state_bytes\taccess_bytes\tgroup_view_bytes\t" \
    "motif_view_bytes\tborrowed_region_bytes\tbump_bytes\tconstructors\t" \
    "copy_moves\tdestructors\tstable_address_failures\t" \
    "live_value_failures\tguard_failures\tchecksum\ttimer_boundaries\t" \
    "cpu_start\tcpu_end\tvoluntary_context_switches\t" \
    "involuntary_context_switches\tcalibration_ticks\tcalibration_ns"
  if ($0 != expected) {
    print "unexpected compiled-motif host-qualification raw header" > "/dev/stderr"
    fatal = 1
    exit 3
  }
  next
}
{
  expected_round = ($4 + 0) <= 15 ? 1 : 2
  expected_position = ($4 + 0) % 2 ? "AB" : "BA"
  if (NF != 54 || $1 + 0 != expected_occasion || \
      ($2 + 0 != 4096 && $2 + 0 != 16384) || \
      ($3 + 0 != 1 && $3 + 0 != 2) || $4 + 0 < 1 || $4 + 0 > 30 || \
      $3 + 0 != expected_round || $5 != expected_position || \
      ($6 != "A" && $6 != "B") || $7 !~ /^[0-9]+$/ || \
      $10 != "compiled-motif-confirmation-v2" || \
      ($11 != "dense" && $11 != "padded") || $12 != "high" || \
      $13 + 0 != 4 || $14 != "manual_direct" || \
      $15 + 0 <= 0 || $16 + 0 <= 0) {
    print "invalid compiled-motif host-qualification row at line " NR > "/dev/stderr"
    fatal = 1
    exit 3
  }
  group = group_key($2 + 0, $11, $6)
  identity = group SUBSEP ($4 + 0)
  if (identity in seen_sample) {
    print "duplicate compiled-motif host-qualification row at line " NR > "/dev/stderr"
    fatal = 1
    exit 3
  }
  seen_sample[identity] = 1
  if (!(group in seen_group)) {
    seen_group[group] = 1
    groups[++group_count] = group
    geometry[group] = $2 + 0
    recipe[group] = $11
    side[group] = $6
    operations[group] = $15 + 0
    objects[group] = $20 + 0
    required[group] = $22 + 0
    checksum[group] = $47
    minimum_elapsed[group] = $16 + 0
    frequency_min[group] = $8 + 0
    frequency_max[group] = $8 + 0
  }
  if ($15 + 0 != operations[group] || $20 + 0 != objects[group] || \
      $22 + 0 != required[group] || $47 != checksum[group])
    correctness_failure = 1
  if ($16 + 0 < minimum_elapsed[group]) minimum_elapsed[group] = $16 + 0
  if ($8 + 0 < frequency_min[group]) frequency_min[group] = $8 + 0
  if ($9 + 0 < frequency_min[group]) frequency_min[group] = $9 + 0
  if ($8 + 0 > frequency_max[group]) frequency_max[group] = $8 + 0
  if ($9 + 0 > frequency_max[group]) frequency_max[group] = $9 + 0
  if ($8 + 0 <= 0 || $9 + 0 <= 0 || $16 + 0 < 10000000 || \
      $49 + 0 != $7 + 0 || $50 + 0 != $7 + 0 || \
      $53 + 0 <= 0 || $54 + 0 <= 0)
    acquisition_failure = 1
  scale = ($2 + 0) / 4096
  expected_groups = $11 == "dense" ? 3 : 16 * scale + 1
  expected_objects = ($11 == "dense" ? 45 : 34) * scale
  expected_object_bytes = ($11 == "dense" ? 3200 : 2240) * scale
  expected_required = 3200 * scale
  expected_padding = ($11 == "dense" ? 0 : 960) * scale
  expected_alignment = $11 == "dense" ? 8 : 128
  inner = ($15 + 0) * 4
  lifetimes = inner * expected_objects
  if ($15 + 0 != 131072 || $17 + 0 != 0 || \
      $18 + 0 != expected_groups || $19 + 0 != 0 || \
      $20 + 0 != expected_objects || $21 + 0 != expected_object_bytes || \
      $22 + 0 != expected_required || $23 + 0 != expected_padding || \
      $24 + 0 != expected_alignment || $25 + 0 != $2 + 0 || \
      $26 + 0 != inner || $27 + 0 != 0 || $28 + 0 != 0 || \
      $29 + 0 != 0 || $30 + 0 != 0 || $31 + 0 != 0 || \
      $32 + 0 != 0 || $33 + 0 != 0 || $34 + 0 != 0 || \
      $35 + 0 != 0 || $36 + 0 != 0 || $37 + 0 != 0 || \
      $38 + 0 != 0 || $39 + 0 != 32 || $40 + 0 != 0 || \
      $41 + 0 != lifetimes || $42 + 0 != 0 || $43 + 0 != lifetimes || \
      $44 + 0 != 0 || $45 + 0 != 0 || $46 + 0 != 0 || \
      $47 + 0 <= 0 || $48 + 0 != 2)
    correctness_failure = 1
  round = $3 + 0
  position = ++sample_count[group]
  round_position = ++round_count[group SUBSEP round]
  observations[observation_key("time", group, position)] = ($16 + 0) / ($15 + 0)
  observations[observation_key("time", bucket_key(group, round), round_position)] = \
    ($16 + 0) / ($15 + 0)
  observations[observation_key("calibration", group, position)] = ($53 + 0) / ($54 + 0)
  observations[observation_key("calibration", bucket_key(group, round), round_position)] = \
    ($53 + 0) / ($54 + 0)
  voluntary[group] += $51 + 0
  if ($52 + 0 > 0) ++involuntary_samples[group SUBSEP round]
  if ($52 + 0 > max_involuntary[group]) max_involuntary[group] = $52 + 0
}
END {
  if (fatal) exit 3
  if (group_count == 0) {
    print "raw input has no samples" > "/dev/stderr"
    exit 3
  }
  print "occasion", "geometry", "side", "recipe", "samples", \
        "median_ns_per_phase", "p95_ns_per_phase", "mad_ns_per_phase", \
        "noise_percent", "round1_median_ns_per_phase", \
        "round1_noise_percent", "round2_median_ns_per_phase", \
        "round2_noise_percent", "round_drift_percent", \
        "calibration_ticks_per_ns", "calibration_noise_percent", \
        "max_round_calibration_noise_percent", \
        "calibration_round_drift_percent", "frequency_min_khz", \
        "frequency_max_khz", "minimum_elapsed_ns", \
        "voluntary_context_switches", "round1_involuntary_samples", \
        "round2_involuntary_samples", "max_involuntary_context_switches", \
        "operations", "object_count", "required_bytes", "checksum", \
        "status" > summary
  print "occasion", "geometry", "recipe", "rebuilt_ns", "frozen_ns", \
        "symmetric_ratio", "absolute_difference_ns", \
        "rebuilt_noise_percent", "frozen_noise_percent", \
        "rebuilt_round_drift_percent", "frozen_round_drift_percent", \
        "rebuilt_stability", "frozen_stability", "status" > comparisons
  expected_samples = test_samples != 0 ? test_samples : 15
  for (group_index = 1; group_index <= group_count; ++group_index) {
    group = groups[group_index]
    count = sample_count[group]
    calculate("time", group, count, "time|" group)
    median_time[group] = calculated["time|" group "|median"]
    pooled_noise[group] = calculated["time|" group "|noise"]
    p95_index = int(count * 0.95)
    if (p95_index < count * 0.95) ++p95_index
    if (p95_index < 1) p95_index = 1
    p95 = observations[observation_key("time", group, p95_index)]
    for (round = 1; round <= 2; ++round) {
      bucket = bucket_key(group, round)
      round_samples = round_count[group SUBSEP round]
      if (round_samples > 0) {
        calculate("time", bucket, round_samples, "round-time|" group "|" round)
        round_median[group SUBSEP round] = \
          calculated["round-time|" group "|" round "|median"]
        round_noise[group SUBSEP round] = \
          calculated["round-time|" group "|" round "|noise"]
        calculate("calibration", bucket, round_samples, \
                  "round-calibration|" group "|" round)
        round_calibration_median[group SUBSEP round] = \
          calculated["round-calibration|" group "|" round "|median"]
        round_calibration_noise[group SUBSEP round] = \
          calculated["round-calibration|" group "|" round "|noise"]
      }
    }
    calculate("calibration", group, count, "calibration|" group)
    calibration_median[group] = calculated["calibration|" group "|median"]
    calibration_noise[group] = calculated["calibration|" group "|noise"]
    round_drift[group] = median_time[group] == 0 ? 0 : \
      abs(round_median[group SUBSEP 1] - round_median[group SUBSEP 2]) * \
      100 / median_time[group]
    calibration_drift[group] = calibration_median[group] == 0 ? 0 : \
      abs(round_calibration_median[group SUBSEP 1] - \
          round_calibration_median[group SUBSEP 2]) * 100 / calibration_median[group]
    max_round_noise = round_noise[group SUBSEP 1]
    if (round_noise[group SUBSEP 2] > max_round_noise)
      max_round_noise = round_noise[group SUBSEP 2]
    max_calibration_noise = round_calibration_noise[group SUBSEP 1]
    if (round_calibration_noise[group SUBSEP 2] > max_calibration_noise)
      max_calibration_noise = round_calibration_noise[group SUBSEP 2]
    if (count != expected_samples * 2 || \
        round_count[group SUBSEP 1] != expected_samples || \
        round_count[group SUBSEP 2] != expected_samples)
      acquisition_failure = 1
    stability[group] = "pass"
    if (pooled_noise[group] > 5 || max_round_noise > 5)
      stability[group] = "noisy"
    else if (round_drift[group] > 5)
      stability[group] = "drift"
    else if (voluntary[group] != 0 || \
             involuntary_samples[group SUBSEP 1] * 5 > expected_samples || \
             involuntary_samples[group SUBSEP 2] * 5 > expected_samples || \
             max_involuntary[group] > 1)
      stability[group] = "scheduler"
    else if (calibration_noise[group] > 1 || max_calibration_noise > 1 || \
             calibration_drift[group] > 1)
      stability[group] = "calibration"
    if (stability[group] != "pass") stability_failure = 1
    print expected_occasion, geometry[group], side[group], recipe[group], count, \
          sprintf("%.6f", median_time[group]), sprintf("%.6f", p95), \
          sprintf("%.6f", calculated["time|" group "|mad"]), \
          sprintf("%.3f", pooled_noise[group]), \
          sprintf("%.6f", round_median[group SUBSEP 1]), \
          sprintf("%.3f", round_noise[group SUBSEP 1]), \
          sprintf("%.6f", round_median[group SUBSEP 2]), \
          sprintf("%.3f", round_noise[group SUBSEP 2]), \
          sprintf("%.3f", round_drift[group]), \
          sprintf("%.9f", calibration_median[group]), \
          sprintf("%.3f", calibration_noise[group]), \
          sprintf("%.3f", max_calibration_noise), \
          sprintf("%.3f", calibration_drift[group]), frequency_min[group], \
          frequency_max[group], minimum_elapsed[group], voluntary[group] + 0, \
          involuntary_samples[group SUBSEP 1] + 0, \
          involuntary_samples[group SUBSEP 2] + 0, max_involuntary[group] + 0, \
          operations[group], objects[group], required[group], checksum[group], \
          stability[group] >> summary
  }
  emit_comparison(4096, "dense")
  emit_comparison(4096, "padded")
  emit_comparison(16384, "dense")
  emit_comparison(16384, "padded")
  if (group_count != 8 || emitted_comparisons != 4) acquisition_failure = 1
  decision = "qualify"
  if (acquisition_failure) decision = "retry"
  else if (correctness_failure || stability_failure || identity_failure)
    decision = "stop"
  print "metric", "value" > assessment
  print "occasion", expected_occasion >> assessment
  print "group_count", group_count >> assessment
  print "comparison_count", emitted_comparisons >> assessment
  print "acquisition", acquisition_failure ? "invalid" : "valid" >> assessment
  print "correctness", correctness_failure ? "fail" : "pass" >> assessment
  print "stability", stability_failure ? "fail" : "pass" >> assessment
  print "identity", identity_failure ? "fail" : "pass" >> assessment
  print "decision", decision >> assessment
  if (decision == "retry") exit 5
  if (decision != "qualify") exit 4
}
' "$raw"
