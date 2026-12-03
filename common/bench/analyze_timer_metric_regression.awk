BEGIN {
  FS = OFS = "\t"
  if (expected_iterations == "") expected_iterations = 100000
  if (expected_batch == "") expected_batch = 64
  raw_header = "run\tvariant\tmode\tschema\tfamily\titerations\tbatch\t" \
               "required_bytes\tsupplied_bytes\tshort_rejected\t" \
               "elapsed_ns\tns_per_operation\tcompletions\t" \
               "expired_results\tcancelled_results\tmetric_expirations\t" \
               "metric_cancellations\tshutdown_cancellations\t" \
               "clock_failures\texpiry_batches\tmaximum_expiry_batch\t" \
               "backend_waits\tzero_timeout_waits\twake_requests\t" \
               "wake_calls\tcurrent\tcapacity\thigh_water\trejections\t" \
               "allocations\tdeallocations\tmap\tunmap\tadvice\t" \
               "residency\tlock\tunlock\tclock_calls\tchecksum\tstatus"
  print "schema", "family", "metric", "variant", "samples", "median", \
        "p95", "mad", "mad_over_median", "threshold", "decision"
}

NR == 1 {
  if (NF != 40 || $0 != raw_header) {
    print "timer-metric regression: unexpected input schema" > "/dev/stderr"
    malformed = 1
  }
  next
}

function checksum() {
  return $8 + $13 + $14 * 3 + $15 * 5 + $16 * 7 + $17 * 11 + \
         $18 * 13 + $19 * 17 + $20 * 19 + $21 * 23 + $22 * 29 + \
         $23 * 31 + $24 * 37 + $25 * 41 + $27 * 43 + $28 * 47 + \
         $38 * 53
}

function unsigned_integer(value) {
  return value ~ /^(0|[1-9][0-9]*)$/
}

function numeric_fields_valid(    field) {
  if (!unsigned_integer($4)) return 0
  for (field = 6; field <= 11; ++field)
    if (!unsigned_integer($field)) return 0
  if ($12 !~ /^([0-9]+)(\.[0-9]+)?$/) return 0
  for (field = 13; field <= 40; ++field)
    if (!unsigned_integer($field)) return 0
  return 1
}

function absolute(value) { return value < 0 ? -value : value }

function validate_common() {
  return NF == 40 && numeric_fields_valid() && $4 == 1 && $5 == $3 && \
         ($3 == "timer-expiry" || $3 == "timer-cancel-half" || \
          $3 == "timer-backend-count") && \
         $6 == expected_iterations && $7 == expected_batch && \
         $8 > 0 && $8 == $9 && $10 == 1 && $11 > 0 && $12 > 0 && \
         absolute($12 - $11 / $6) <= 0.000501 && \
         $13 == $6 && $18 == 0 && $19 == 0 && $26 == 0 && \
         $27 == expected_batch && $29 == 0 && $30 == 0 && $31 == 0 && \
         $32 == 0 && $33 == 0 && $34 == 0 && $35 == 0 && $36 == 0 && \
         $37 == 0 && $39 == checksum() && $40 == 1
}

function validate_mode(mode,    blocks) {
  blocks = int(($6 + $7 - 1) / $7)
  if (mode == "timer-expiry")
    return $14 == $6 && $15 == 0 && $16 == $6 && $17 == 0 && \
           $20 == blocks && $21 == $7 && $22 == 0 && $23 == 0 && \
           $24 == $6 && $25 == $6 && $28 == $7 && \
           $38 == 2 * $6 + blocks
  if (mode == "timer-cancel-half")
    return $14 == $6 / 2 && $15 == $6 / 2 && $16 == $6 / 2 && \
           $17 == $6 / 2 && $20 == blocks && $21 == $7 && \
           $22 == 0 && $23 == 0 && $24 == $6 + $6 / 2 && \
           $25 == $24 && $28 == $7 && $38 == 2 * $6 + blocks
  if (mode == "timer-backend-count")
    return $14 == 0 && $15 == 0 && $16 == 0 && $17 == 0 && \
           $20 == 0 && $21 == 0 && $22 == $6 && $23 == $6 / 2 && \
           $24 == 0 && $25 == 0 && $28 == 0 && $38 == 0
  return 0
}

{
  if (!validate_common() || !validate_mode($3)) {
    print "timer-metric regression: invalid exact row " NR > "/dev/stderr"
    malformed = 1
  }

  if ($1 !~ /^(0|[1-9][0-9]*)$/ || $1 > 30) {
    print "timer-metric regression: invalid run identifier" > "/dev/stderr"
    malformed = 1
    next
  }
  if ($1 == 0) {
    if ($2 != "baseline-warmup" && $2 != "candidate-warmup") {
      print "timer-metric regression: invalid warmup variant" > "/dev/stderr"
      malformed = 1
      next
    }
    warmup_key = $3 SUBSEP $2
    if (warmup_key in warmup_seen) {
      print "timer-metric regression: duplicate warmup" > "/dev/stderr"
      malformed = 1
      next
    }
    if (($2 == "baseline-warmup" &&
         (($3 SUBSEP "candidate-warmup") in warmup_seen ||
          retained_started[$3])) ||
        ($2 == "candidate-warmup" &&
         !(($3 SUBSEP "baseline-warmup") in warmup_seen))) {
      print "timer-metric regression: noncanonical warmup order" \
            > "/dev/stderr"
      malformed = 1
      next
    }
    warmup_seen[warmup_key] = 1
    next
  }
  if ($2 != "baseline" && $2 != "candidate") {
    print "timer-metric regression: invalid retained variant" > "/dev/stderr"
    malformed = 1
    next
  }
  if (!(($3 SUBSEP "baseline-warmup") in warmup_seen) ||
      !(($3 SUBSEP "candidate-warmup") in warmup_seen)) {
    print "timer-metric regression: retained row precedes warmups" \
          > "/dev/stderr"
    malformed = 1
    next
  }
  retained_started[$3] = 1
  if (next_run[$3] == 0) next_run[$3] = 1
  first_variant = ($1 % 2) == 1 ? "baseline" : "candidate"
  second_variant = ($1 % 2) == 1 ? "candidate" : "baseline"
  if (pair_stage[$3] == 0) {
    if ($1 != next_run[$3] || $2 != first_variant) {
      print "timer-metric regression: noncanonical first row in pair" \
            > "/dev/stderr"
      malformed = 1
      next
    }
    pair_stage[$3] = 1
  } else {
    if ($1 != next_run[$3] || $2 != second_variant) {
      print "timer-metric regression: noncanonical second row in pair" \
            > "/dev/stderr"
      malformed = 1
      next
    }
    pair_stage[$3] = 0
    ++next_run[$3]
  }
  row_key = $3 SUBSEP $2 SUBSEP $1
  if (row_key in seen) {
    print "timer-metric regression: duplicate retained row" > "/dev/stderr"
    malformed = 1
    next
  }
  seen[row_key] = 1
  collect($3, $2, $1, $11 / $6)
}

function collect(family, variant, run, value, key, pair_key, initial_key) {
  key = family SUBSEP variant
  values[key, ++counts[key]] = value + 0
  if (run <= 15) {
    initial_key = "initial" SUBSEP family SUBSEP variant
    values[initial_key, ++counts[initial_key]] = value + 0
  }
  pair_key = family SUBSEP variant SUBSEP run
  paired[pair_key] = value + 0
  if (run > maximum_run[family]) maximum_run[family] = run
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
  if (count % 2 == 0)
    return (work[count / 2] + work[count / 2 + 1]) / 2
  return work[int(count / 2) + 1]
}

function variability_decision(count, relative_mad) {
  if (count < 15) return "insufficient"
  if (relative_mad <= 0.03) return "stable"
  if (count < 30) return "extend-to-30"
  return "informational-noisy"
}

function validate_pairs(family,    run, count, baseline, candidate,
                        ratio_key, baseline_initial, candidate_initial,
                        baseline_median, candidate_median,
                        baseline_relative, candidate_relative) {
  count = maximum_run[family]
  if (pair_stage[family] != 0 || next_run[family] != count + 1) {
    print "timer-metric regression: incomplete canonical pair topology for " \
          family > "/dev/stderr"
    malformed = 1
  }
  if (count != 15 && count != 30) {
    print "timer-metric regression: invalid sample count for " family \
          > "/dev/stderr"
    malformed = 1
    return
  }
  if (counts[family SUBSEP "baseline"] != count ||
      counts[family SUBSEP "candidate"] != count) {
    print "timer-metric regression: noncanonical row count for " family \
          > "/dev/stderr"
    malformed = 1
  }
  if (count == 30) {
    baseline_initial = "initial" SUBSEP family SUBSEP "baseline"
    candidate_initial = "initial" SUBSEP family SUBSEP "candidate"
    baseline_median = ordered_stat(baseline_initial, 50)
    candidate_median = ordered_stat(candidate_initial, 50)
    baseline_relative = median_absolute_deviation( \
        baseline_initial, baseline_median) / baseline_median
    candidate_relative = median_absolute_deviation( \
        candidate_initial, candidate_median) / candidate_median
    if (baseline_relative <= 0.03 && candidate_relative <= 0.03) {
      print "timer-metric regression: stable mode was extended to 30: " \
            family > "/dev/stderr"
      malformed = 1
    }
  }
  for (run = 1; run <= count; ++run) {
    baseline = family SUBSEP "baseline" SUBSEP run
    candidate = family SUBSEP "candidate" SUBSEP run
    if (!(baseline in paired) || !(candidate in paired) ||
        paired[baseline] == 0) {
      print "timer-metric regression: incomplete pair " family "/" run \
            > "/dev/stderr"
      malformed = 1
      continue
    }
    ratio_key = family SUBSEP "paired-candidate-over-baseline"
    values[ratio_key, ++counts[ratio_key]] = \
        paired[candidate] / paired[baseline]
  }
}

function validate_warmups(family) {
  if (!(family SUBSEP "baseline-warmup" in warmup_seen) ||
      !(family SUBSEP "candidate-warmup" in warmup_seen)) {
    print "timer-metric regression: missing canonical warmups for " family \
          > "/dev/stderr"
    malformed = 1
  }
}

function emit_side(family, variant,    key, count, median, p95, mad,
                   relative, decision) {
  key = family SUBSEP variant
  count = counts[key]
  median = ordered_stat(key, 50)
  p95 = ordered_stat(key, 95)
  mad = median_absolute_deviation(key, median)
  relative = median == 0 ? 0 : mad / median
  side_median[family, variant] = median
  side_relative[family, variant] = relative
  decision = variability_decision(count, relative)
  printf "1\t%s\tns_per_operation\t%s\t%d\t%.9g\t%.9g\t%.9g\t%.9g\t-\t%s\n", \
         family, variant, count, median, p95, mad, relative, decision
}

function emit_decisions(family,    count, ratio, decision, key,
                        paired_median, paired_p95, paired_mad,
                        paired_relative) {
  count = counts[family SUBSEP "baseline"]
  ratio = side_median[family, "candidate"] / \
          side_median[family, "baseline"]
  if (side_relative[family, "baseline"] > 0.03 ||
      side_relative[family, "candidate"] > 0.03)
    decision = count < 30 ? "extend-to-30" : "informational-noisy"
  else
    decision = ratio <= 1.05 ? "pass" : "fail"
  printf "1\t%s\tns_per_operation\tcandidate-over-baseline\t%d\t%.9g\t-\t-\t-\t<=1.05\t%s\n", \
         family, count, ratio, decision

  key = family SUBSEP "paired-candidate-over-baseline"
  paired_median = ordered_stat(key, 50)
  paired_p95 = ordered_stat(key, 95)
  paired_mad = median_absolute_deviation(key, paired_median)
  paired_relative = paired_median == 0 ? 0 : paired_mad / paired_median
  printf "1\t%s\tns_per_operation\tpaired-candidate-over-baseline\t%d\t%.9g\t%.9g\t%.9g\t%.9g\t-\t%s\n", \
         family, count, paired_median, paired_p95, paired_mad,
         paired_relative, decision
}

END {
  if (malformed) exit 1

  validate_warmups("timer-expiry")
  validate_warmups("timer-cancel-half")
  validate_warmups("timer-backend-count")
  validate_pairs("timer-expiry")
  validate_pairs("timer-cancel-half")
  validate_pairs("timer-backend-count")
  if (malformed) exit 1

  emit_side("timer-expiry", "baseline")
  emit_side("timer-expiry", "candidate")
  emit_decisions("timer-expiry")
  emit_side("timer-cancel-half", "baseline")
  emit_side("timer-cancel-half", "candidate")
  emit_decisions("timer-cancel-half")
  emit_side("timer-backend-count", "baseline")
  emit_side("timer-backend-count", "candidate")
  emit_decisions("timer-backend-count")
}
