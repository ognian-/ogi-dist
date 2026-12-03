BEGIN {
  FS = OFS = "\t"
  expected_header = "run\tvariant\tmode\tschema\tfamily\tinput_count\t" \
      "operations\telapsed_ns\tns_per_operation\tfinal_size\tpieces\t" \
      "blocks\tallocations\tdeallocations\tdeallocated_bytes\t" \
      "tail_walk_steps\talias_piece_scans\tdestructions\t" \
      "page_start_zones\tpage_words_scanned\thash_calls\tprobe_steps\t" \
      "capacity_before\tcapacity_after\tchecksum"
  print "schema", "mode", "input_count", "metric", "variant", "samples", \
        "median", "p95", "mad", "mad_over_median", "threshold", "decision"
}

NR == 1 {
  if (NF != 25 || $0 != expected_header) {
    print "runtime-asymptotics A3/A4: unexpected input schema" > "/dev/stderr"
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

function numeric_row(    field, expected_ns, delta) {
  if (!unsigned_integer($1) || !unsigned_integer($4) ||
      $9 !~ /^[0-9]+([.][0-9]+)?$/)
    return 0
  for (field = 6; field <= 8; ++field)
    if (!unsigned_integer($field)) return 0
  for (field = 10; field <= 25; ++field)
    if (!unsigned_integer($field)) return 0
  if ($7 == 0 || $8 == 0 || $9 <= 0) return 0
  expected_ns = $8 / $7
  delta = $9 - expected_ns
  if (delta < 0) delta = -delta
  return delta <= 0.00051
}

function zero_range(first, last,    field) {
  for (field = first; field <= last; ++field)
    if ($field != 0) return 0
  return 1
}

function expected_chain_blocks(count) {
  if (count == 4096) return 205
  if (count == 8192) return 410
  if (count == 16384) return 820
  if (count == 32768) return 1639
  if (count == 65536) return 3277
  return 0
}

function expected_tuple(mode, count) {
  if (mode == "chain-erase")
    return count == 4096 || count == 8192 || count == 16384 ||
           count == 32768 || count == 65536
  if (mode == "page-distribution")
    return count == 2 || count == 4 || count == 8 || count == 16 ||
           count == 32
  return 0
}

function validate_chain(count,    blocks) {
  blocks = expected_chain_blocks(count)
  return blocks != 0 && $5 == "chain_erase_range" && $6 == count &&
         $7 == count && $10 == 2 && $11 == 2 && $12 == blocks &&
         $13 == 0 && $14 == blocks && $15 == count * 192 &&
         $16 == 0 && $17 == 0 && $18 == count &&
         zero_range(19, 24) && $25 == count + 3
}

function validate_page(count,    minimum_zones) {
  minimum_zones = count >= 8 ? int((count + 1) / 2) : 1
  return $5 == "page_multi_distribution" && $6 == count && $7 == count &&
         $10 == count && zero_range(11, 18) &&
         $19 >= minimum_zones && $19 <= count &&
         $20 >= count && zero_range(21, 24)
}

function expected_variant(run, first_in_pair) {
  if (run % 2 == 1)
    return first_in_pair ? "baseline" : "candidate"
  return first_in_pair ? "candidate" : "baseline"
}

function validate_sequence(group,    position, retained_position,
                           expected_run, first_in_pair, variant) {
  position = ++sequence_count[group]
  if (position == 1)
    return $1 == 0 && $2 == "baseline-warmup"
  if (position == 2)
    return $1 == 0 && $2 == "candidate-warmup"
  retained_position = position - 2
  expected_run = int((retained_position + 1) / 2)
  first_in_pair = retained_position % 2 == 1
  variant = expected_variant(expected_run, first_in_pair)
  return $1 == expected_run && $2 == variant
}

{
  tuple_ok = expected_tuple($3, $6)
  exact_ok = $3 == "chain-erase" ? validate_chain($6) :
             $3 == "page-distribution" ? validate_page($6) : 0
  if (NF != 25 || !numeric_row() || $4 != 1 || !tuple_ok || !exact_ok) {
    print "runtime-asymptotics A3/A4: invalid exact row " NR > "/dev/stderr"
    malformed = 1
  }

  group = $3 SUBSEP $6
  if (!(group in groups)) {
    groups[group] = 1
    ++group_count
  }
  if (!validate_sequence(group)) {
    print "runtime-asymptotics A3/A4: invalid AB/BA order at row " NR \
          > "/dev/stderr"
    malformed = 1
  }

  if ($1 == 0) {
    warmup_key = group SUBSEP $2
    if (($2 != "baseline-warmup" && $2 != "candidate-warmup") ||
        ++warmups[warmup_key] != 1) {
      print "runtime-asymptotics A3/A4: invalid warmup at row " NR \
            > "/dev/stderr"
      malformed = 1
    }
    next
  }

  if (!positive_integer($1) || $1 > 30 ||
      ($2 != "baseline" && $2 != "candidate")) {
    print "runtime-asymptotics A3/A4: invalid retained identity at row " NR \
          > "/dev/stderr"
    malformed = 1
    next
  }
  row_key = group SUBSEP $2 SUBSEP $1
  if (row_key in seen) {
    print "runtime-asymptotics A3/A4: duplicate retained row " NR \
          > "/dev/stderr"
    malformed = 1
    next
  }
  seen[row_key] = 1
  collect($3, $6, $2, $1, $8 / $7)
}

function collect(mode, count, variant, run, value, key, pair_key, group) {
  key = mode SUBSEP count SUBSEP variant
  values[key, ++counts[key]] = value + 0
  pair_key = mode SUBSEP count SUBSEP variant SUBSEP run
  paired[pair_key] = value + 0
  group = mode SUBSEP count
  if (run > maximum_run[group]) maximum_run[group] = run
}

function clear_work(    item) {
  for (item in work) delete work[item]
}

function sort_work(count,    gap, item, scan, value) {
  for (gap = int(count / 2); gap != 0; gap = int(gap / 2)) {
    for (item = gap + 1; item <= count; ++item) {
      value = work[item]
      scan = item
      while (scan > gap && work[scan - gap] > value) {
        work[scan] = work[scan - gap]
        scan -= gap
      }
      work[scan] = value
    }
  }
}

function ordered_stat(key, numerator, limit,    count, item, rank) {
  clear_work()
  count = counts[key]
  if (limit > 0 && limit < count) count = limit
  for (item = 1; item <= count; ++item) work[item] = values[key, item]
  sort_work(count)
  if (numerator == 50 && count % 2 == 0)
    return (work[count / 2] + work[count / 2 + 1]) / 2
  rank = int((count * numerator + 99) / 100)
  if (rank < 1) rank = 1
  if (rank > count) rank = count
  return work[rank]
}

function median_absolute_deviation(key, limit,    count, median, item) {
  count = counts[key]
  if (limit > 0 && limit < count) count = limit
  median = ordered_stat(key, 50, limit)
  clear_work()
  for (item = 1; item <= count; ++item) {
    work[item] = values[key, item] - median
    if (work[item] < 0) work[item] = -work[item]
  }
  sort_work(count)
  if (count % 2 == 0) return (work[count / 2] + work[count / 2 + 1]) / 2
  return work[int(count / 2) + 1]
}

function relative_mad(key, limit,    median, mad) {
  median = ordered_stat(key, 50, limit)
  mad = median_absolute_deviation(key, limit)
  return median == 0 ? 0 : mad / median
}

function validate_pairs(mode, count,    group, samples, run, baseline,
                        candidate, ratio_key, baseline_key, candidate_key) {
  group = mode SUBSEP count
  if (warmups[group SUBSEP "baseline-warmup"] != 1 ||
      warmups[group SUBSEP "candidate-warmup"] != 1) {
    print "runtime-asymptotics A3/A4: invalid warmups for " mode "/" count \
          > "/dev/stderr"
    malformed = 1
  }
  samples = maximum_run[group]
  baseline_key = group SUBSEP "baseline"
  candidate_key = group SUBSEP "candidate"
  if ((samples != 15 && samples != 30) || counts[baseline_key] != samples ||
      counts[candidate_key] != samples ||
      sequence_count[group] != 2 + 2 * samples) {
    print "runtime-asymptotics A3/A4: invalid sample count for " mode "/" \
          count > "/dev/stderr"
    malformed = 1
    return
  }
  for (run = 1; run <= samples; ++run) {
    baseline = group SUBSEP "baseline" SUBSEP run
    candidate = group SUBSEP "candidate" SUBSEP run
    if (!(baseline in paired) || !(candidate in paired) ||
        paired[baseline] <= 0) {
      print "runtime-asymptotics A3/A4: incomplete pair " mode "/" count \
            "/" run > "/dev/stderr"
      malformed = 1
      continue
    }
    ratio_key = group SUBSEP "paired-candidate-over-baseline"
    values[ratio_key, ++counts[ratio_key]] = paired[candidate] / paired[baseline]
  }
  if (samples == 30 && relative_mad(baseline_key, 15) <= 0.03 &&
      relative_mad(candidate_key, 15) <= 0.03) {
    print "runtime-asymptotics A3/A4: unnecessary extension for " mode "/" \
          count > "/dev/stderr"
    malformed = 1
  }
}

function side_decision(key, samples, relative) {
  if (samples == 15 && relative > 0.03) return "extend-to-30"
  if (samples == 30 && relative > 0.03) return "informational-noisy"
  return "stable"
}

function emit_side(mode, count, variant,    key, samples, median, p95, mad,
                   relative, decision) {
  key = mode SUBSEP count SUBSEP variant
  samples = counts[key]
  median = ordered_stat(key, 50, 0)
  p95 = ordered_stat(key, 95, 0)
  mad = median_absolute_deviation(key, 0)
  relative = median == 0 ? 0 : mad / median
  side_median[mode, count, variant] = median
  side_relative[mode, count, variant] = relative
  decision = side_decision(key, samples, relative)
  printf "1\t%s\t%d\tns_per_operation\t%s\t%d\t%.9g\t%.9g\t%.9g\t%.9g\t-\t%s\n", \
         mode, count, variant, samples, median, p95, mad, relative, decision
}

function emit_decisions(mode, count,    samples, unstable, ratio, decision,
                        key, paired_median, paired_p95, paired_mad,
                        paired_relative) {
  samples = counts[mode SUBSEP count SUBSEP "baseline"]
  unstable = side_relative[mode, count, "baseline"] > 0.03 ||
             side_relative[mode, count, "candidate"] > 0.03
  ratio = side_median[mode, count, "candidate"] / \
          side_median[mode, count, "baseline"]
  if (samples == 15 && unstable)
    decision = "extend-to-30"
  else if (samples == 30 && unstable)
    decision = "informational-noisy"
  else
    decision = ratio <= 1.05 ? "pass" : "fail"
  printf "1\t%s\t%d\tns_per_operation\tcandidate-over-baseline\t%d\t%.9g\t-\t-\t-\t<=1.05\t%s\n", \
         mode, count, samples, ratio, decision

  key = mode SUBSEP count SUBSEP "paired-candidate-over-baseline"
  paired_median = ordered_stat(key, 50, 0)
  paired_p95 = ordered_stat(key, 95, 0)
  paired_mad = median_absolute_deviation(key, 0)
  paired_relative = paired_median == 0 ? 0 : paired_mad / paired_median
  printf "1\t%s\t%d\tns_per_operation\tpaired-candidate-over-baseline\t%d\t%.9g\t%.9g\t%.9g\t%.9g\t-\t%s\n", \
         mode, count, samples, paired_median, paired_p95, paired_mad,
         paired_relative, decision
}

function process_group(mode, count) {
  expected_group = mode SUBSEP count
  if (!(expected_group in groups)) {
    print "runtime-asymptotics A3/A4: missing tuple " mode "/" count \
          > "/dev/stderr"
    malformed = 1
  }
  validate_pairs(mode, count)
  ordered_groups[++ordered_group_count] = expected_group
}

END {
  if (NR < 2) malformed = 1
  process_group("chain-erase", 4096)
  process_group("chain-erase", 8192)
  process_group("chain-erase", 16384)
  process_group("chain-erase", 32768)
  process_group("chain-erase", 65536)
  process_group("page-distribution", 2)
  process_group("page-distribution", 4)
  process_group("page-distribution", 8)
  process_group("page-distribution", 16)
  process_group("page-distribution", 32)
  if (group_count != ordered_group_count) {
    print "runtime-asymptotics A3/A4: unexpected tuple topology" \
          > "/dev/stderr"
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
