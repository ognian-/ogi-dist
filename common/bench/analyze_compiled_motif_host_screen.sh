#!/bin/sh
set -eu

if [ "$#" -ne 4 ]; then
  echo "usage: $0 RAW.tsv SUMMARY.tsv ASSESSMENT.tsv EXPECTED_CPU_COUNT" >&2
  exit 2
fi

raw=$1
summary=$2
assessment=$3
expected_cpu_count=$4
case "$expected_cpu_count" in
  *[!0-9]*|'') echo "EXPECTED_CPU_COUNT must be a positive integer" >&2; exit 2 ;;
esac
if [ "$expected_cpu_count" -eq 0 ]; then
  echo "EXPECTED_CPU_COUNT must be a positive integer" >&2
  exit 2
fi
for output in "$summary" "$assessment"; do
  if [ "$output" = "$raw" ]; then
    echo "analyzer outputs must not overwrite raw input" >&2
    exit 2
  fi
done

awk -F '\t' -v OFS='\t' -v summary="$summary" \
  -v assessment="$assessment" -v expected_cpu_count="$expected_cpu_count" '
function abs(value) { return value < 0 ? -value : value }
function observation_key(metric, cpu, position) {
  return metric SUBSEP cpu SUBSEP position
}
function sort_observations(metric, cpu, count, i, j, temporary) {
  for (i = 2; i <= count; ++i) {
    temporary = observations[observation_key(metric, cpu, i)]
    j = i - 1
    while (j >= 1 && observations[observation_key(metric, cpu, j)] > temporary) {
      observations[observation_key(metric, cpu, j + 1)] = observations[observation_key(metric, cpu, j)]
      --j
    }
    observations[observation_key(metric, cpu, j + 1)] = temporary
  }
}
function median(metric, cpu, count, middle) {
  middle = int(count / 2)
  if (count % 2) return observations[observation_key(metric, cpu, middle + 1)]
  return (observations[observation_key(metric, cpu, middle)] + \
          observations[observation_key(metric, cpu, middle + 1)]) / 2
}
function calculate(metric, cpu, count, prefix, sample, value) {
  sort_observations(metric, cpu, count)
  value = median(metric, cpu, count)
  calculated[prefix "|median"] = value
  for (sample = 1; sample <= count; ++sample)
    observations[observation_key(metric "-deviation", cpu, sample)] = \
      abs(observations[observation_key(metric, cpu, sample)] - value)
  sort_observations(metric "-deviation", cpu, count)
  calculated[prefix "|mad"] = median(metric "-deviation", cpu, count)
  calculated[prefix "|noise"] = value == 0 ? 0 : \
    calculated[prefix "|mad"] * 100 / value
}
NR == 1 {
  expected = "cpu\tsample\tfrequency_before_khz\tfrequency_after_khz\t" \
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
    print "unexpected compiled-motif host-screen raw header" > "/dev/stderr"
    fatal = 1
    exit 3
  }
  next
}
{
  if (NF != 49 || $1 !~ /^[0-9]+$/ || $2 !~ /^[0-9]+$/ || \
      $2 + 0 < 1 || $2 + 0 > 12 || \
      $5 != "compiled-motif-confirmation-v2" || $6 != "padded" || \
      $7 != "high" || $8 + 0 != 4 || $9 != "manual_direct" || \
      $10 + 0 <= 0 || $11 + 0 <= 0) {
    print "invalid compiled-motif host-screen row at line " NR > "/dev/stderr"
    fatal = 1
    exit 3
  }
  cpu = $1 + 0
  identity = cpu SUBSEP ($2 + 0)
  if (identity in seen_sample) {
    print "duplicate compiled-motif host-screen row at line " NR > "/dev/stderr"
    fatal = 1
    exit 3
  }
  seen_sample[identity] = 1
  if (!(cpu in seen_cpu)) {
    seen_cpu[cpu] = 1
    cpus[++cpu_count] = cpu
    checksum[cpu] = $42
    if (cpu_count == 1) campaign_checksum = $42
    min_elapsed[cpu] = $11 + 0
    frequency_min[cpu] = $3 + 0
    frequency_max[cpu] = $3 + 0
  }
  ++sample_count[cpu]
  if ($11 + 0 < min_elapsed[cpu]) min_elapsed[cpu] = $11 + 0
  if ($3 + 0 < frequency_min[cpu]) frequency_min[cpu] = $3 + 0
  if ($4 + 0 < frequency_min[cpu]) frequency_min[cpu] = $4 + 0
  if ($3 + 0 > frequency_max[cpu]) frequency_max[cpu] = $3 + 0
  if ($4 + 0 > frequency_max[cpu]) frequency_max[cpu] = $4 + 0
  if ($3 + 0 <= 0 || $4 + 0 <= 0 || $11 + 0 < 10000000 || \
      $44 + 0 != cpu || $45 + 0 != cpu || $48 + 0 <= 0 || $49 + 0 <= 0)
    acquisition_failure = 1
  inner = ($10 + 0) * 4
  lifetimes = inner * 34
  if ($12 + 0 != 0 || $13 + 0 != 17 || $14 + 0 != 0 || \
      $15 + 0 != 34 || $16 + 0 != 2240 || $17 + 0 != 3200 || \
      $18 + 0 != 960 || $19 + 0 != 128 || $20 + 0 != 4096 || \
      $21 + 0 != inner || $22 + 0 != 0 || $23 + 0 != 0 || \
      $24 + 0 != 0 || $25 + 0 != 0 || $26 + 0 != 0 || \
      $27 + 0 != 0 || $28 + 0 != 0 || $29 + 0 != 0 || \
      $30 + 0 != 0 || $31 + 0 != 0 || $32 + 0 != 0 || \
      $33 + 0 != 0 || $34 + 0 != 32 || $35 + 0 != 0 || \
      $36 + 0 != lifetimes || $37 + 0 != 0 || $38 + 0 != lifetimes || \
      $39 + 0 != 0 || $40 + 0 != 0 || $41 + 0 != 0 || \
      $42 != checksum[cpu] || $42 != campaign_checksum || \
      $42 + 0 <= 0 || $43 + 0 != 2)
    correctness_failure = 1
  position = sample_count[cpu]
  observations[observation_key("time", cpu, position)] = ($11 + 0) / ($10 + 0)
  observations[observation_key("calibration", cpu, position)] = ($48 + 0) / ($49 + 0)
  voluntary[cpu] += $46 + 0
  involuntary_total[cpu] += $47 + 0
  if ($47 + 0 > 0) ++involuntary_samples[cpu]
  if ($47 + 0 > max_involuntary[cpu]) max_involuntary[cpu] = $47 + 0
}
END {
  if (fatal) exit 3
  print "cpu", "samples", "median_ns_per_phase", "mad_ns_per_phase", \
        "timing_noise_percent", "calibration_ticks_per_ns", \
        "calibration_noise_percent", "frequency_min_khz", \
        "frequency_max_khz", "minimum_elapsed_ns", \
        "voluntary_context_switches", "involuntary_samples", \
        "involuntary_context_switches", "max_involuntary_context_switches", \
        "status" > summary
  if (cpu_count != expected_cpu_count) acquisition_failure = 1
  selected = -1
  for (cpu_index = 1; cpu_index <= cpu_count; ++cpu_index) {
    cpu = cpus[cpu_index]
    count = sample_count[cpu]
    if (count > 0) {
      calculate("time", cpu, count, "time|" cpu)
      calculate("calibration", cpu, count, "calibration|" cpu)
    }
    timing_noise = calculated["time|" cpu "|noise"]
    calibration_noise = calculated["calibration|" cpu "|noise"]
    status = "eligible"
    if (count != 12) {
      status = "acquisition"
      acquisition_failure = 1
    } else if (timing_noise > 5) {
      status = "noisy"
    } else if (calibration_noise > 1) {
      status = "calibration"
    } else if (voluntary[cpu] != 0 || involuntary_samples[cpu] > 2 || \
               max_involuntary[cpu] > 1) {
      status = "scheduler"
    }
    if (status == "eligible") {
      ++eligible_count
      if (selected < 0 || involuntary_samples[cpu] < involuntary_samples[selected] || \
          (involuntary_samples[cpu] == involuntary_samples[selected] && \
           involuntary_total[cpu] < involuntary_total[selected]) || \
          (involuntary_samples[cpu] == involuntary_samples[selected] && \
           involuntary_total[cpu] == involuntary_total[selected] && \
           timing_noise < selected_noise) || \
          (involuntary_samples[cpu] == involuntary_samples[selected] && \
           involuntary_total[cpu] == involuntary_total[selected] && \
           timing_noise == selected_noise && cpu < selected)) {
        selected = cpu
        selected_noise = timing_noise
      }
    }
    print cpu, count, sprintf("%.6f", calculated["time|" cpu "|median"]), \
          sprintf("%.6f", calculated["time|" cpu "|mad"]), \
          sprintf("%.3f", timing_noise), \
          sprintf("%.9f", calculated["calibration|" cpu "|median"]), \
          sprintf("%.3f", calibration_noise), frequency_min[cpu], \
          frequency_max[cpu], min_elapsed[cpu], voluntary[cpu] + 0, \
          involuntary_samples[cpu] + 0, involuntary_total[cpu] + 0, \
          max_involuntary[cpu] + 0, status >> summary
  }
  decision = "qualify"
  if (acquisition_failure || correctness_failure || selected < 0)
    decision = "stop"
  print "metric", "value" > assessment
  print "cpu_count", cpu_count >> assessment
  print "eligible_cpu_count", eligible_count + 0 >> assessment
  print "selected_cpu", selected < 0 ? "none" : selected >> assessment
  print "acquisition", acquisition_failure ? "invalid" : "valid" >> assessment
  print "correctness", correctness_failure ? "fail" : "pass" >> assessment
  print "decision", decision >> assessment
  if (acquisition_failure) exit 5
  if (correctness_failure || selected < 0) exit 4
}
' "$raw"
