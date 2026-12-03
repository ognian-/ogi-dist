BEGIN {
  FS = OFS = "\t"
  expected_header = "run\tvariant\tmode\tschema\tfamily\titerations\t" \
      "elapsed_ns\tns_per_operation\taccepted_posts\trejected_posts\t" \
      "executions\tcompletion_records\tchecksum\texpected_checksum\t" \
      "futex_waits\tfutex_timed_waits\tfutex_wake_ones\t" \
      "futex_wake_alls\tallocations\tdeallocations\tmaps\tunmaps\t" \
      "advice\tresidency\tlock\tunlock\tbacking_bytes\tproducer_cpu\t" \
      "worker_cpu\tstatus"
  print "schema", "family", "metric", "variant", "samples", "median", \
        "p95", "mad", "mad_over_median", "threshold", "decision"
}

NR == 1 {
  if (NF != 30 || $0 != expected_header) {
    print "runtime-wse-e5 analysis: unexpected input schema" > "/dev/stderr"
    malformed = 1
  }
  next
}

function unsigned_integer(value) {
  return value ~ /^(0|[1-9][0-9]*)$/
}

function positive_integer(value) {
  return value ~ /^[1-9][0-9]*$/
}

function expected_sum(iterations, lhs, rhs) {
  lhs = iterations
  rhs = iterations + 1
  if (lhs % 2 == 0)
    lhs /= 2
  else
    rhs /= 2
  return lhs * rhs
}

function numeric_row(    i) {
  if (!unsigned_integer($1) || !unsigned_integer($4) ||
      $8 !~ /^[0-9]+([.][0-9]+)?$/)
    return 0
  for (i = 6; i <= 7; ++i)
    if (!unsigned_integer($i)) return 0
  for (i = 9; i <= 30; ++i)
    if (!unsigned_integer($i)) return 0
  return $7 > 0 && $8 > 0
}

function validate_exact(mode,    iterations, checksum) {
  iterations = mode == "local-chain" ? 1000000 : 100000
  checksum = expected_sum(iterations)
  if ($5 != mode || $6 != iterations || $9 != iterations || $10 != 0 ||
      $11 != iterations || $13 != checksum || $14 != checksum ||
      $16 != 0 || $18 != 0 || $19 != 0 || $20 != 0 || $21 != 0 ||
      $22 != 0 || $23 != 0 || $24 != 0 || $25 != 0 || $26 != 0 ||
      $27 <= 0 || $28 != producer_cpu || $29 != worker_cpu || $30 != 1)
    return 0
  if (mode == "local-chain")
    return $12 == 1 && $15 == 1 && $17 == 1
  return $12 == iterations && $15 == iterations && $17 == iterations
}

{
  if (NF != 30 || !numeric_row() || $4 != 1 ||
      ($3 != "local-chain" && $3 != "park-wake") ||
      !validate_exact($3)) {
    print "runtime-wse-e5 analysis: invalid exact row " NR > "/dev/stderr"
    malformed = 1
  }

  groups[$3] = 1
  if ($1 == 0) {
    if ($2 != "baseline-warmup" && $2 != "candidate-warmup") {
      print "runtime-wse-e5 analysis: invalid warmup variant at row " NR \
            > "/dev/stderr"
      malformed = 1
    } else if (++warmups[$3 SUBSEP $2] != 1) {
      print "runtime-wse-e5 analysis: duplicate warmup at row " NR \
            > "/dev/stderr"
      malformed = 1
    }
    next
  }

  if (!positive_integer($1) || $1 > 30 ||
      ($2 != "baseline" && $2 != "candidate")) {
    print "runtime-wse-e5 analysis: invalid retained identity at row " NR \
          > "/dev/stderr"
    malformed = 1
    next
  }
  row_key = $3 SUBSEP $2 SUBSEP $1
  if (row_key in seen) {
    print "runtime-wse-e5 analysis: duplicate retained row at " NR \
          > "/dev/stderr"
    malformed = 1
    next
  }
  seen[row_key] = 1
  collect($3, $2, $1, $7 / $6)
}

function collect(family, variant, run, value, key, pair_key) {
  key = family SUBSEP variant
  values[key, ++counts[key]] = value + 0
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
  if (count % 2 == 0) return (work[count / 2] + work[count / 2 + 1]) / 2
  return work[int(count / 2) + 1]
}

function variability_decision(count, relative_mad) {
  if (count < 15) return "insufficient"
  if (relative_mad <= 0.03) return "stable"
  if (count < 30) return "extend-to-30"
  return "informational-noisy"
}

function validate_pairs(family,    run, count, baseline, candidate,
                        ratio_key) {
  if (warmups[family SUBSEP "baseline-warmup"] != 1 ||
      warmups[family SUBSEP "candidate-warmup"] != 1) {
    print "runtime-wse-e5 analysis: invalid warmups for " family \
          > "/dev/stderr"
    malformed = 1
  }
  count = maximum_run[family]
  if ((count != 15 && count != 30) ||
      counts[family SUBSEP "baseline"] != count ||
      counts[family SUBSEP "candidate"] != count) {
    print "runtime-wse-e5 analysis: invalid sample count for " family \
          > "/dev/stderr"
    malformed = 1
    return
  }
  for (run = 1; run <= count; ++run) {
    baseline = family SUBSEP "baseline" SUBSEP run
    candidate = family SUBSEP "candidate" SUBSEP run
    if (!(baseline in paired) || !(candidate in paired) ||
        paired[baseline] <= 0) {
      print "runtime-wse-e5 analysis: incomplete pair " family "/" run \
            > "/dev/stderr"
      malformed = 1
      continue
    }
    ratio_key = family SUBSEP "paired-candidate-over-baseline"
    values[ratio_key, ++counts[ratio_key]] = paired[candidate] / paired[baseline]
  }
}

function emit_side(family, variant,    key, count, median, p95, mad, relative,
                   decision) {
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

function emit_decisions(family,    count, ratio, unstable, decision, key,
                        paired_median, paired_p95, paired_mad,
                        paired_relative) {
  count = counts[family SUBSEP "baseline"]
  ratio = side_median[family, "candidate"] / side_median[family, "baseline"]
  unstable = side_relative[family, "baseline"] > 0.03 ||
             side_relative[family, "candidate"] > 0.03
  if (!unstable)
    decision = ratio <= 1.05 ? "pass" : "fail"
  else
    decision = count < 30 ? "extend-to-30" : "fail-noisy"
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
  if (NR < 2 || producer_cpu !~ /^(0|[1-9][0-9]*)$/ ||
      worker_cpu !~ /^(0|[1-9][0-9]*)$/ || producer_cpu == worker_cpu ||
      length(groups) != 2)
    malformed = 1
  validate_pairs("local-chain")
  validate_pairs("park-wake")
  if (malformed) exit 1

  emit_side("local-chain", "baseline")
  emit_side("local-chain", "candidate")
  emit_decisions("local-chain")
  emit_side("park-wake", "baseline")
  emit_side("park-wake", "candidate")
  emit_decisions("park-wake")
}
