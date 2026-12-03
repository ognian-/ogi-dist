BEGIN {
  FS = OFS = "\t"
  print "schema", "family", "metric", "variant", "samples", "median", \
        "p95", "mad", "mad_over_median", "threshold", "decision"
}

NR == 1 {
  if ($1 != "run" || $2 != "variant" || $3 != "mode" ||
      $4 != "schema" || $5 != "record") {
    print "runtime-observability analysis: unexpected input schema" > "/dev/stderr"
    malformed = 1
  }
  next
}

$1 > 0 && $2 == "metrics-off" && $3 == "steady" &&
    $5 == "summary" && $7 == "mixed_runtime" {
  collect("steady", "operations_per_second", "metrics-off", $1, $11)
  collect("steady", "p50_ns", "metrics-off", $1, $12)
  collect("steady", "p95_ns", "metrics-off", $1, $13)
  collect("steady", "p99_ns", "metrics-off", $1, $14)
  next
}

$1 > 0 && $2 == "metrics-on" && $3 == "steady" &&
    $5 == "summary" && $7 == "mixed_runtime" {
  collect("steady", "operations_per_second", "metrics-on", $1, $11)
  collect("steady", "p50_ns", "metrics-on", $1, $12)
  collect("steady", "p95_ns", "metrics-on", $1, $13)
  collect("steady", "p99_ns", "metrics-on", $1, $14)
  next
}

$1 > 0 && $2 == "snapshot-off" && $3 == "snapshot" &&
    $5 == "summary" && $7 == "aggregate_snapshot_read" {
  collect("snapshot", "operations_per_second", "metrics-off", $1, $11)
  next
}

$1 > 0 && $2 == "snapshot-on" && $3 == "snapshot" &&
    $5 == "summary" && $7 == "aggregate_snapshot_read" {
  collect("snapshot", "operations_per_second", "metrics-on", $1, $11)
  next
}

$1 > 0 && ($2 == "metrics-off" || $2 == "metrics-on") &&
    $3 == "steady" && $5 == "latency_sample" && $7 == "task_edge" {
  sample_key = $1 SUBSEP $2
  sequence_key = sample_key SUBSEP $9
  if ((sequence_key in sample_sequence) || $9 < 1 || $9 > $15 ||
      ($16 != 4096)) {
    print "runtime-observability analysis: invalid latency reservoir row" \
          > "/dev/stderr"
    malformed = 1
  }
  sample_sequence[sequence_key] = 1
  ++sample_counts[sample_key]
  if (!(sample_key in sample_seen)) {
    sample_seen[sample_key] = $15
    sample_capacity[sample_key] = $16
  } else if (sample_seen[sample_key] != $15 ||
             sample_capacity[sample_key] != $16) {
    print "runtime-observability analysis: inconsistent latency reservoir" \
          > "/dev/stderr"
    malformed = 1
  }
  next
}

function collect(family_name, metric_name, variant_name, run, value,
                 key, pair_key) {
  key = family_name SUBSEP metric_name SUBSEP variant_name
  values[key, ++counts[key]] = value + 0
  pair_key = family_name SUBSEP metric_name SUBSEP variant_name SUBSEP run
  paired[pair_key] = value + 0
}

function clear_work(    i) {
  for (i in work) delete work[i]
}

function sort_work(count,    gap, i, j, value) {
  for (gap = int(count / 2); gap != 0; gap = int(gap / 2)) {
    for (i = gap + 1; i <= count; ++i) {
      value = work[i]
      j = i
      while (j > gap && work[j - gap] > value) {
        work[j] = work[j - gap]
        j -= gap
      }
      work[j] = value
    }
  }
}

function ordered_stat(key, numerator,    count, i, rank) {
  clear_work()
  count = counts[key]
  for (i = 1; i <= count; ++i) work[i] = values[key, i]
  sort_work(count)
  if (numerator == 50 && count % 2 == 0)
    return (work[count / 2] + work[count / 2 + 1]) / 2
  rank = int((count * numerator + 99) / 100)
  if (rank < 1) rank = 1
  if (rank > count) rank = count
  return work[rank]
}

function median_absolute_deviation(key, median,    count, i) {
  clear_work()
  count = counts[key]
  for (i = 1; i <= count; ++i) {
    work[i] = values[key, i] - median
    if (work[i] < 0) work[i] = -work[i]
  }
  sort_work(count)
  if (count % 2 == 0) return (work[count / 2] + work[count / 2 + 1]) / 2
  return work[int(count / 2) + 1]
}

function make_ratios(family_name, metric_name,    run, off_key, on_key,
                     ratio_key, off_pair, on_pair) {
  off_key = family_name SUBSEP metric_name SUBSEP "metrics-off"
  on_key = family_name SUBSEP metric_name SUBSEP "metrics-on"
  ratio_key = family_name SUBSEP metric_name SUBSEP "paired-on-over-off"
  if (counts[off_key] != expected_pairs || counts[on_key] != expected_pairs) {
    print "runtime-observability analysis: missing " family_name "/" \
          metric_name " process pairs" > "/dev/stderr"
    malformed = 1
    return
  }
  for (run = 1; run <= expected_pairs; ++run) {
    off_pair = family_name SUBSEP metric_name SUBSEP "metrics-off" SUBSEP run
    on_pair = family_name SUBSEP metric_name SUBSEP "metrics-on" SUBSEP run
    if (!(off_pair in paired) || !(on_pair in paired) || paired[off_pair] == 0) {
      print "runtime-observability analysis: incomplete pair " run " for " \
            family_name "/" metric_name > "/dev/stderr"
      malformed = 1
      continue
    }
    values[ratio_key, ++counts[ratio_key]] = paired[on_pair] / paired[off_pair]
  }
}

function variability_decision(count, relative_mad) {
  if (count < 15) return "insufficient"
  if (relative_mad <= 0.03) return "stable"
  if (count < 30) return "extend-to-30"
  return "informational-noisy"
}

function validate_samples(variant_name,    run, key, expected) {
  for (run = 1; run <= expected_pairs; ++run) {
    key = run SUBSEP variant_name
    if (!(key in sample_seen)) {
      print "runtime-observability analysis: missing latency reservoir for " \
            variant_name "/" run > "/dev/stderr"
      malformed = 1
      continue
    }
    expected = sample_seen[key] < sample_capacity[key] ? sample_seen[key] :
                                                        sample_capacity[key]
    if (sample_counts[key] != expected) {
      print "runtime-observability analysis: incomplete latency reservoir for " \
            variant_name "/" run > "/dev/stderr"
      malformed = 1
    }
  }
}

function emit(family_name, metric_name, variant_name,    key, count, median,
              p95, mad, relative_mad, threshold, decision, off_key, on_key,
              off_median, on_median, off_relative, on_relative) {
  key = family_name SUBSEP metric_name SUBSEP variant_name
  count = counts[key]
  if (count == 0) {
    malformed = 1
    return
  }
  median = ordered_stat(key, 50)
  p95 = ordered_stat(key, 95)
  mad = median_absolute_deviation(key, median)
  relative_mad = median == 0 ? 0 : mad / (median < 0 ? -median : median)
  threshold = "-"
  decision = variability_decision(count, relative_mad)

  if (family_name == "steady" && metric_name == "operations_per_second" &&
      variant_name == "paired-on-over-off") {
    threshold = ">=0.90"
    off_key = family_name SUBSEP metric_name SUBSEP "metrics-off"
    on_key = family_name SUBSEP metric_name SUBSEP "metrics-on"
    off_median = ordered_stat(off_key, 50)
    off_relative = off_median == 0 ? 0 :
        median_absolute_deviation(off_key, off_median) / off_median
    on_median = ordered_stat(on_key, 50)
    on_relative = on_median == 0 ? 0 :
        median_absolute_deviation(on_key, on_median) / on_median
    if (count < 15)
      decision = "insufficient"
    else if (off_relative > 0.03 || on_relative > 0.03)
      decision = count < 30 ? "extend-to-30" : "informational-noisy"
    else
      decision = median >= 0.90 ? "pass" : "fail"
  }

  printf "%d\t%s\t%s\t%s\t%d\t%.9g\t%.9g\t%.9g\t%.9g\t%s\t%s\n", \
         1, family_name, metric_name, variant_name, count, median, p95, mad, \
         relative_mad, threshold, decision
}

END {
  if (malformed) exit 1
  if (expected_pairs !~ /^[1-9][0-9]*$/) {
    print "runtime-observability analysis: expected_pairs is invalid" > "/dev/stderr"
    exit 1
  }

  validate_samples("metrics-off")
  validate_samples("metrics-on")
  if (malformed) exit 1

  make_ratios("steady", "operations_per_second")
  make_ratios("steady", "p50_ns")
  make_ratios("steady", "p95_ns")
  make_ratios("steady", "p99_ns")
  make_ratios("snapshot", "operations_per_second")
  if (malformed) exit 1

  emit("steady", "operations_per_second", "metrics-off")
  emit("steady", "operations_per_second", "metrics-on")
  emit("steady", "operations_per_second", "paired-on-over-off")
  emit("steady", "p50_ns", "metrics-off")
  emit("steady", "p50_ns", "metrics-on")
  emit("steady", "p50_ns", "paired-on-over-off")
  emit("steady", "p95_ns", "metrics-off")
  emit("steady", "p95_ns", "metrics-on")
  emit("steady", "p95_ns", "paired-on-over-off")
  emit("steady", "p99_ns", "metrics-off")
  emit("steady", "p99_ns", "metrics-on")
  emit("steady", "p99_ns", "paired-on-over-off")
  emit("snapshot", "operations_per_second", "metrics-off")
  emit("snapshot", "operations_per_second", "metrics-on")
  emit("snapshot", "operations_per_second", "paired-on-over-off")
  if (malformed) exit 1
}
