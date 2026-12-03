BEGIN {
  FS = OFS = "\t"
  expected_header = "run\tvariant\tmode\tschema\tfamily\titerations\t" \
      "batch\trequested_bytes\tclass_bytes\telapsed_ns\t" \
      "ns_per_operation\tallocations\tdeallocations\tmap\tunmap\t" \
      "advice\twake_requests\twake_syscalls\tbackend_waits\t" \
      "wake_drain_syscalls\tregistry_change_syscalls\tregistry_adds\t" \
      "registry_modifies\tregistry_deletes\tduplicates\t" \
      "duplicate_closes\tvalidation_syscalls\tdata_syscalls\t" \
      "completion_posts\tregistry_probes\tspeculative_attempts\t" \
      "speculative_hits\tspeculative_misses\tchecksum"
  print "schema", "family", "batch", "metric", "variant", "samples", \
        "median", "p95", "mad", "mad_over_median", "threshold", \
        "decision"
}

NR == 1 {
  if (NF != 34 || $0 != expected_header) {
    print "runtime-cliff regression: unexpected input schema" > "/dev/stderr"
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

function numeric_row(    i) {
  if (!unsigned_integer($1) || !unsigned_integer($4) ||
      $11 !~ /^[0-9]+([.][0-9]+)?$/)
    return 0
  for (i = 6; i <= 10; ++i)
    if (!unsigned_integer($i)) return 0
  for (i = 12; i <= 34; ++i)
    if (!unsigned_integer($i)) return 0
  return $10 > 0 && $11 > 0
}

function frame_expected(mode) {
  if (mode == "frame-64") return 64
  if (mode == "frame-256") return 256
  if (mode == "frame-1024") return 1024
  if (mode == "frame-2048") return 2048
  if (mode == "frame-2049") return 4096
  if (mode == "frame-4096") return 4096
  if (mode == "frame-16384") return 16384
  if (mode == "frame-65536") return 65536
  if (mode == "frame-oversize") return 0
  return -1
}

function frame_requested(mode, value) {
  if (mode == "frame-oversize") return 65537
  value = mode
  sub(/^frame-/, "", value)
  return value + 0
}

function zero_range(first, last,    i) {
  for (i = first; i <= last; ++i)
    if ($i != 0) return 0
  return 1
}

function bit_xor(lhs, rhs,    result, bit, lhs_bit, rhs_bit) {
  result = 0
  bit = 1
  while (lhs > 0 || rhs > 0) {
    lhs_bit = lhs % 2
    rhs_bit = rhs % 2
    if (lhs_bit != rhs_bit) result += bit
    lhs = int(lhs / 2)
    rhs = int(rhs / 2)
    bit *= 2
  }
  return result
}

function validate_frame(mode,    expected_class, requested) {
  expected_class = frame_expected(mode)
  requested = frame_requested(mode)
  return expected_class >= 0 &&
         $5 == (expected_class == 0 ? "frame_oversize_reject" : "frame") &&
         $6 == 1000000 && $7 == 1 && $8 == requested &&
         $9 == expected_class && zero_range(12, 33) &&
         $34 == bit_xor(requested, expected_class)
}

function advice_family(mode) {
  if (mode == "advice-immediate") return "page_immediate_advice"
  if (mode == "advice-deferred") return "page_deferred_advice"
  if (mode == "advice-skip") return "page_skip_advice"
  if (mode == "chain-extent") return "chain_extent_advice"
  return ""
}

function advice_calls(mode) {
  if (mode == "advice-immediate") return 1000000
  if (mode == "advice-deferred" || mode == "chain-extent") return 15625
  return 0
}

function validate_advice(mode) {
  return advice_family(mode) != "" && $5 == advice_family(mode) &&
         $6 == 1000000 && $7 == 64 && $8 == 4096 && $9 == 0 &&
         zero_range(12, 15) && $16 == advice_calls(mode) &&
         zero_range(17, 33) && $34 == 1000000
}

function reactor_write_checksum(operations, batch,
                                base, extra, idx, target, total) {
  base = int(operations / batch)
  extra = operations % batch
  total = 0
  for (idx = 0; idx < batch; ++idx) {
    target = base + (idx < extra ? 1 : 0)
    total += target * (idx + 2)
  }
  return total
}

function validate_reactor(mode,    ready, missed, expected_family,
                          expected_checksum, maximum_wakes) {
  ready = mode == "reactor-read" || mode == "reactor-write"
  missed = mode == "reactor-miss-read"
  expected_family = mode == "reactor-read" ? "reactor_ready_read" :
                    mode == "reactor-write" ? "reactor_ready_write" :
                    "reactor_initial_miss_read"
  maximum_wakes = $7 == 1 ? 1 : int(($7 + 3) / 4)
  expected_checksum = mode == "reactor-write" ? \
      reactor_write_checksum(100000, $7) : 200000
  if ((!ready && !missed) || $5 != expected_family || $6 != 100000 ||
      ($7 != 1 && $7 != 16 && $7 != 64) || $8 != 1 || $9 != 0 ||
      !zero_range(12, 16) || $17 != $7 || $18 < 1 ||
      $18 > maximum_wakes || $20 != 2 * $18 || $25 != $6 ||
      $26 != $6 || $27 != 2 * $6 || $29 != 0 || $30 < 2 * $6 ||
      $30 > 6 * $6 || $31 != $6 || $34 != expected_checksum)
    return 0
  # After the final ready completion, main can snapshot immediately or after
  # the reactor has entered its next idle backend wait. Both outcomes are the
  # same measured transaction path; a second wait is not.
  if (ready)
    return $19 <= 1 && $21 == 0 && $22 == 0 && $23 == 0 && $24 == 0 &&
           $28 == $6 && $32 == $6 && $33 == 0
  return $19 > 0 && $21 == 2 * $6 && $22 == $6 && $23 == 0 && $24 == $6 &&
         $28 == 2 * $6 && $32 == 0 && $33 == $6
}

{
  is_frame = $3 ~ /^frame-(64|256|1024|2048|2049|4096|16384|65536|oversize)$/
  is_advice = $3 ~ /^(advice-immediate|advice-deferred|advice-skip|chain-extent)$/
  is_reactor = $3 ~ /^reactor-(read|write|miss-read)$/
  if (NF != 34 || !numeric_row() || $4 != 1 ||
      (!is_frame && !is_advice && !is_reactor) ||
      (is_frame && !validate_frame($3)) ||
      (is_advice && !validate_advice($3)) ||
      (is_reactor && !validate_reactor($3))) {
    print "runtime-cliff regression: invalid exact row " NR > "/dev/stderr"
    malformed = 1
  }

  group = $3 SUBSEP $7
  groups[group] = 1
  if ($1 == 0) {
    if ($2 != "baseline-warmup" && $2 != "candidate-warmup") {
      print "runtime-cliff regression: invalid warmup variant at row " NR \
            > "/dev/stderr"
      malformed = 1
    } else {
      warmup_key = group SUBSEP $2
      if (++warmups[warmup_key] != 1) {
        print "runtime-cliff regression: duplicate warmup at row " NR \
              > "/dev/stderr"
        malformed = 1
      }
    }
    next
  }

  if (!positive_integer($1) || $1 > 30 ||
      ($2 != "baseline" && $2 != "candidate")) {
    print "runtime-cliff regression: invalid retained identity at row " NR \
          > "/dev/stderr"
    malformed = 1
    next
  }
  row_key = group SUBSEP $2 SUBSEP $1
  if (row_key in seen) {
    print "runtime-cliff regression: duplicate retained row at " NR \
          > "/dev/stderr"
    malformed = 1
    next
  }
  seen[row_key] = 1
  collect($3, $7, $2, $1, $10 / $6)
}

function collect(family, batch, variant, run, value, key, pair_key, group) {
  key = family SUBSEP batch SUBSEP variant
  values[key, ++counts[key]] = value + 0
  pair_key = family SUBSEP batch SUBSEP variant SUBSEP run
  paired[pair_key] = value + 0
  group = family SUBSEP batch
  if (run > maximum_run[group]) maximum_run[group] = run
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

function validate_pairs(family, batch,    group, run, count, baseline,
                        candidate, ratio_key) {
  group = family SUBSEP batch
  if (warmups[group SUBSEP "baseline-warmup"] != 1 ||
      warmups[group SUBSEP "candidate-warmup"] != 1) {
    print "runtime-cliff regression: invalid warmups for " family "/" batch \
          > "/dev/stderr"
    malformed = 1
  }
  count = maximum_run[group]
  if ((count != 15 && count != 30) ||
      counts[group SUBSEP "baseline"] != count ||
      counts[group SUBSEP "candidate"] != count) {
    print "runtime-cliff regression: invalid sample count for " family "/" \
          batch > "/dev/stderr"
    malformed = 1
    return
  }
  for (run = 1; run <= count; ++run) {
    baseline = group SUBSEP "baseline" SUBSEP run
    candidate = group SUBSEP "candidate" SUBSEP run
    if (!(baseline in paired) || !(candidate in paired) ||
        paired[baseline] <= 0) {
      print "runtime-cliff regression: incomplete pair " family "/" batch \
            "/" run > "/dev/stderr"
      malformed = 1
      continue
    }
    ratio_key = group SUBSEP "paired-candidate-over-baseline"
    values[ratio_key, ++counts[ratio_key]] = paired[candidate] / paired[baseline]
  }
}

function emit_side(family, batch, variant,    key, count, median, p95, mad,
                   relative, decision) {
  key = family SUBSEP batch SUBSEP variant
  count = counts[key]
  median = ordered_stat(key, 50)
  p95 = ordered_stat(key, 95)
  mad = median_absolute_deviation(key, median)
  relative = median == 0 ? 0 : mad / median
  side_median[family, batch, variant] = median
  side_relative[family, batch, variant] = relative
  decision = variability_decision(count, relative)
  printf "1\t%s\t%d\tns_per_operation\t%s\t%d\t%.9g\t%.9g\t%.9g\t%.9g\t-\t%s\n", \
         family, batch, variant, count, median, p95, mad, relative, decision
}

function emit_decisions(family, batch,    count, ratio, unstable, decision,
                        key, paired_median, paired_p95, paired_mad,
                        paired_relative) {
  count = counts[family SUBSEP batch SUBSEP "baseline"]
  ratio = side_median[family, batch, "candidate"] / \
          side_median[family, batch, "baseline"]
  unstable = side_relative[family, batch, "baseline"] > 0.03 ||
             side_relative[family, batch, "candidate"] > 0.03
  if (!unstable)
    decision = ratio <= 1.05 ? "pass" : "fail"
  else if (count < 30)
    decision = "extend-to-30"
  else if (family == "frame-oversize")
    decision = "informational-exact-only"
  else
    decision = "fail-noisy"
  printf "1\t%s\t%d\tns_per_operation\tcandidate-over-baseline\t%d\t%.9g\t-\t-\t-\t<=1.05\t%s\n", \
         family, batch, count, ratio, decision

  key = family SUBSEP batch SUBSEP "paired-candidate-over-baseline"
  paired_median = ordered_stat(key, 50)
  paired_p95 = ordered_stat(key, 95)
  paired_mad = median_absolute_deviation(key, paired_median)
  paired_relative = paired_median == 0 ? 0 : paired_mad / paired_median
  printf "1\t%s\t%d\tns_per_operation\tpaired-candidate-over-baseline\t%d\t%.9g\t%.9g\t%.9g\t%.9g\t-\t%s\n", \
         family, batch, count, paired_median, paired_p95, paired_mad,
         paired_relative, decision
}

function process_group(family, batch) {
  validate_pairs(family, batch)
  ordered_groups[++ordered_group_count] = family SUBSEP batch
}

END {
  if (NR < 2) malformed = 1
  process_group("frame-64", 1)
  process_group("frame-256", 1)
  process_group("frame-1024", 1)
  process_group("frame-2048", 1)
  process_group("frame-2049", 1)
  process_group("frame-4096", 1)
  process_group("frame-16384", 1)
  process_group("frame-65536", 1)
  process_group("frame-oversize", 1)
  process_group("advice-immediate", 64)
  process_group("advice-deferred", 64)
  process_group("advice-skip", 64)
  process_group("chain-extent", 64)
  process_group("reactor-read", 1)
  process_group("reactor-read", 16)
  process_group("reactor-read", 64)
  process_group("reactor-write", 1)
  process_group("reactor-write", 16)
  process_group("reactor-write", 64)
  process_group("reactor-miss-read", 1)
  process_group("reactor-miss-read", 16)
  process_group("reactor-miss-read", 64)
  if (length(groups) != ordered_group_count) {
    print "runtime-cliff regression: unexpected group topology" > "/dev/stderr"
    malformed = 1
  }
  if (malformed) exit 1

  for (group_index = 1; group_index <= ordered_group_count; ++group_index) {
    split(ordered_groups[group_index], group_parts, SUBSEP)
    emit_side(group_parts[1], group_parts[2], "baseline")
    emit_side(group_parts[1], group_parts[2], "candidate")
    emit_decisions(group_parts[1], group_parts[2])
  }
}
