#!/bin/sh

set -eu

LC_ALL=C
export LC_ALL

script_dir=$(CDPATH= cd "$(dirname "$0")" && pwd)
bench_dir=$script_dir/../bench
cliff_analyzer=$bench_dir/analyze_runtime_cliff_regression.awk
asymptotics_analyzer=$bench_dir/analyze_runtime_asymptotics_a3_a4.awk
wse_analyzer=$bench_dir/analyze_runtime_wse_e5.awk
timer_analyzer=$bench_dir/analyze_timer_metric_regression.awk
observability_validator=$bench_dir/validate_runtime_observability.awk

for required in "$cliff_analyzer" "$asymptotics_analyzer" "$wse_analyzer" \
                "$timer_analyzer" "$observability_validator"; do
  if [ ! -r "$required" ]; then
    echo "missing benchmark analyzer: $required" >&2
    exit 1
  fi
done

work=$(mktemp -d "${TMPDIR:-/tmp}/ogi-benchmark-analyzers.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM

fail() {
  echo "runtime benchmark analyzer test: $*" >&2
  exit 1
}

for runner in "$bench_dir/run_runtime_observability.sh" \
              "$bench_dir/run_runtime_cliff_regression.sh" \
              "$bench_dir/run_runtime_asymptotics_a3_a4.sh" \
              "$bench_dir/run_runtime_wse_e5.sh" \
              "$bench_dir/run_timer_metric_regression.sh"; do
  if ! sh -n "$runner"; then
    fail "runner syntax check failed: $runner"
  fi
  if awk '
    /\[[^]]*(==|!=|=|-eq|-ne|-lt|-le|-gt|-ge)[[:space:]]*$/ &&
        $0 !~ /\\[[:space:]]*$/ { split_test = 1 }
    END { exit split_test ? 0 : 1 }
  ' "$runner"; then
    fail "runner splits a test expression without continuation: $runner"
  fi
done

expect_pass() {
  check=$1
  shift
  if ! "$@" >"$work/$check.out" 2>"$work/$check.err"; then
    sed -n '1,20p' "$work/$check.err" >&2
    fail "$check unexpectedly failed"
  fi
}

expect_reject() {
  check=$1
  shift
  if "$@" >"$work/$check.out" 2>"$work/$check.err"; then
    fail "$check unexpectedly passed"
  fi
}

require_rows() {
  check=$1
  expected=$2
  expression=$3
  input=$4
  observed=$(awk -F '\t' "$expression { ++count } END { print count + 0 }" \
    "$input")
  if [ "$observed" -ne "$expected" ]; then
    fail "$check observed $observed rows; expected $expected"
  fi
}

generate_cliff() {
  destination=$1
  pairs=$2
  profile=$3
  awk -v pairs="$pairs" -v profile="$profile" '
    BEGIN {
      OFS = "\t"
      CONVFMT = OFMT = "%.17g"
      print "run\tvariant\tmode\tschema\tfamily\titerations\tbatch\t" \
            "requested_bytes\tclass_bytes\telapsed_ns\t" \
            "ns_per_operation\tallocations\tdeallocations\tmap\tunmap\t" \
            "advice\twake_requests\twake_syscalls\tbackend_waits\t" \
            "wake_drain_syscalls\tregistry_change_syscalls\tregistry_adds\t" \
            "registry_modifies\tregistry_deletes\tduplicates\t" \
            "duplicate_closes\tvalidation_syscalls\tdata_syscalls\t" \
            "completion_posts\tregistry_probes\tspeculative_attempts\t" \
            "speculative_hits\tspeculative_misses\tchecksum"

      add("frame-64", 1)
      add("frame-256", 1)
      add("frame-1024", 1)
      add("frame-2048", 1)
      add("frame-2049", 1)
      add("frame-4096", 1)
      add("frame-16384", 1)
      add("frame-65536", 1)
      add("frame-oversize", 1)
      add("advice-immediate", 64)
      add("advice-deferred", 64)
      add("advice-skip", 64)
      add("chain-extent", 64)
      add("reactor-read", 1)
      add("reactor-read", 16)
      add("reactor-read", 64)
      add("reactor-write", 1)
      add("reactor-write", 16)
      add("reactor-write", 64)
      add("reactor-miss-read", 1)
      add("reactor-miss-read", 16)
      add("reactor-miss-read", 64)

      for (group = 1; group <= group_count; ++group) {
        mode = group_mode[group]
        batch = group_batch[group]
        emit(0, "baseline-warmup", mode, batch)
        emit(0, "candidate-warmup", mode, batch)
        for (run = 1; run <= pairs; ++run) {
          if (run % 2) {
            emit(run, "baseline", mode, batch)
            emit(run, "candidate", mode, batch)
          } else {
            emit(run, "candidate", mode, batch)
            emit(run, "baseline", mode, batch)
          }
        }
      }
    }

    function add(mode, batch) {
      group_mode[++group_count] = mode
      group_batch[group_count] = batch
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

    function write_checksum(operations, batch,    base, extra, idx, target, total) {
      base = int(operations / batch)
      extra = operations % batch
      total = 0
      for (idx = 0; idx < batch; ++idx) {
        target = base + (idx < extra ? 1 : 0)
        total += target * (idx + 2)
      }
      return total
    }

    function nanoseconds(variant, run,    value) {
      if (profile == "noisy") {
        value = run % 3 == 1 ? 50 : run % 3 == 2 ? 100 : 150
        return variant ~ /^candidate/ ? value * 1.02 : value
      }
      if (profile == "regression" && variant ~ /^candidate/) return 106
      return variant ~ /^candidate/ ? 102 : 100
    }

    function reset(    field) {
      for (field = 1; field <= 34; ++field) value[field] = 0
    }

    function output(    field, line) {
      line = value[1]
      for (field = 2; field <= 34; ++field)
        line = line OFS value[field]
      print line
    }

    function emit(run, variant, mode, batch,    iterations, requested, class_bytes, advice_calls, ready, ns) {
      reset()
      value[1] = run
      value[2] = variant
      value[3] = mode
      value[4] = 1
      value[7] = batch
      if (mode ~ /^frame-/) {
        iterations = 1000000
        requested = mode == "frame-oversize" ? 65537 : substr(mode, 7) + 0
        class_bytes = requested
        if (mode == "frame-2049") class_bytes = 4096
        if (mode == "frame-oversize") class_bytes = 0
        value[5] = class_bytes == 0 ? "frame_oversize_reject" : "frame"
        value[8] = requested
        value[9] = class_bytes
        value[34] = bit_xor(requested, class_bytes)
      } else if (mode ~ /^(advice-|chain-extent)/) {
        iterations = 1000000
        value[5] = mode == "advice-immediate" ? "page_immediate_advice" : \
                   mode == "advice-deferred" ? "page_deferred_advice" : \
                   mode == "advice-skip" ? "page_skip_advice" : \
                   "chain_extent_advice"
        value[8] = 4096
        advice_calls = mode == "advice-immediate" ? 1000000 : \
                       mode == "advice-skip" ? 0 : 15625
        value[16] = advice_calls
        value[34] = 1000000
      } else {
        iterations = 100000
        ready = mode != "reactor-miss-read"
        value[5] = mode == "reactor-read" ? "reactor_ready_read" : \
                   mode == "reactor-write" ? "reactor_ready_write" : \
                   "reactor_initial_miss_read"
        value[8] = 1
        value[17] = batch
        value[18] = 1
        value[19] = ready ? 0 : 1
        value[20] = 2
        value[25] = iterations
        value[26] = iterations
        value[27] = 2 * iterations
        value[30] = 2 * iterations
        value[31] = iterations
        if (ready) {
          value[28] = iterations
          value[32] = iterations
        } else {
          value[21] = 2 * iterations
          value[22] = iterations
          value[24] = iterations
          value[28] = 2 * iterations
          value[33] = iterations
        }
        value[34] = mode == "reactor-write" ? \
                    write_checksum(iterations, batch) : 200000
      }
      value[6] = iterations
      ns = nanoseconds(variant, run == 0 ? 1 : run)
      value[10] = int(ns * iterations)
      value[11] = sprintf("%.3f", ns)
      output()
    }
  ' >"$destination"
}

generate_asymptotics() {
  destination=$1
  pairs=$2
  profile=$3
  awk -v pairs="$pairs" -v profile="$profile" '
    BEGIN {
      OFS = "\t"
      CONVFMT = OFMT = "%.17g"
      print "run\tvariant\tmode\tschema\tfamily\tinput_count\t" \
            "operations\telapsed_ns\tns_per_operation\tfinal_size\t" \
            "pieces\tblocks\tallocations\tdeallocations\t" \
            "deallocated_bytes\ttail_walk_steps\talias_piece_scans\t" \
            "destructions\tpage_start_zones\tpage_words_scanned\t" \
            "hash_calls\tprobe_steps\tcapacity_before\tcapacity_after\t" \
            "checksum"
      add("chain-erase", 4096)
      add("chain-erase", 8192)
      add("chain-erase", 16384)
      add("chain-erase", 32768)
      add("chain-erase", 65536)
      add("page-distribution", 2)
      add("page-distribution", 4)
      add("page-distribution", 8)
      add("page-distribution", 16)
      add("page-distribution", 32)
      for (group = 1; group <= group_count; ++group) {
        mode = group_mode[group]
        count = group_count_value[group]
        emit(0, "baseline-warmup", mode, count)
        emit(0, "candidate-warmup", mode, count)
        for (run = 1; run <= pairs; ++run) {
          if (run % 2) {
            emit(run, "baseline", mode, count)
            emit(run, "candidate", mode, count)
          } else {
            emit(run, "candidate", mode, count)
            emit(run, "baseline", mode, count)
          }
        }
      }
    }

    function add(mode, count) {
      group_mode[++group_count] = mode
      group_count_value[group_count] = count
    }

    function blocks(count) {
      if (count == 4096) return 205
      if (count == 8192) return 410
      if (count == 16384) return 820
      if (count == 32768) return 1639
      return 3277
    }

    function nanoseconds(variant, run,    value) {
      if (profile == "noisy") {
        value = run % 3 == 1 ? 50 : run % 3 == 2 ? 100 : 150
        return variant ~ /^candidate/ ? value * 1.02 : value
      }
      if (profile == "regression" && variant ~ /^candidate/) return 106
      return variant ~ /^candidate/ ? 102 : 100
    }

    function emit(run, variant, mode, count,    ns, block_count, field, line) {
      for (field = 1; field <= 25; ++field) value[field] = 0
      value[1] = run
      value[2] = variant
      value[3] = mode
      value[4] = 1
      value[6] = count
      value[7] = count
      ns = nanoseconds(variant, run == 0 ? 1 : run)
      value[8] = int(ns * count)
      value[9] = sprintf("%.3f", ns)
      if (mode == "chain-erase") {
        block_count = blocks(count)
        value[5] = "chain_erase_range"
        value[10] = 2
        value[11] = 2
        value[12] = block_count
        value[14] = block_count
        value[15] = count * 192
        value[18] = count
        value[25] = count + 3
      } else {
        value[5] = "page_multi_distribution"
        value[10] = count
        value[19] = count
        value[20] = count
        value[25] = count * 129
      }
      line = value[1]
      for (field = 2; field <= 25; ++field) line = line OFS value[field]
      print line
    }
  ' >"$destination"
}

generate_wse() {
  destination=$1
  pairs=$2
  profile=$3
  awk -v pairs="$pairs" -v profile="$profile" '
    BEGIN {
      OFS = "\t"
      CONVFMT = OFMT = "%.17g"
      print "run\tvariant\tmode\tschema\tfamily\titerations\t" \
            "elapsed_ns\tns_per_operation\taccepted_posts\trejected_posts\t" \
            "executions\tcompletion_records\tchecksum\texpected_checksum\t" \
            "futex_waits\tfutex_timed_waits\tfutex_wake_ones\t" \
            "futex_wake_alls\tallocations\tdeallocations\tmaps\tunmaps\t" \
            "advice\tresidency\tlock\tunlock\tbacking_bytes\tproducer_cpu\t" \
            "worker_cpu\tstatus"
      emit_family("local-chain")
      emit_family("park-wake")
    }

    function expected_sum(iterations, lhs, rhs) {
      lhs = iterations
      rhs = iterations + 1
      if (lhs % 2 == 0) lhs /= 2
      else rhs /= 2
      return lhs * rhs
    }

    function nanoseconds(variant, run,    value) {
      if (profile == "noisy") {
        value = run % 3 == 1 ? 50 : run % 3 == 2 ? 100 : 150
        return variant ~ /^candidate/ ? value * 1.02 : value
      }
      if (profile == "regression" && variant ~ /^candidate/) return 106
      return variant ~ /^candidate/ ? 102 : 100
    }

    function emit_family(mode,    run) {
      emit(0, "baseline-warmup", mode)
      emit(0, "candidate-warmup", mode)
      for (run = 1; run <= pairs; ++run) {
        if (run % 2) {
          emit(run, "baseline", mode)
          emit(run, "candidate", mode)
        } else {
          emit(run, "candidate", mode)
          emit(run, "baseline", mode)
        }
      }
    }

    function emit(run, variant, mode,    iterations, ns, checksum, records, waits, field, line) {
      iterations = mode == "local-chain" ? 1000000 : 100000
      ns = nanoseconds(variant, run == 0 ? 1 : run)
      checksum = expected_sum(iterations)
      records = mode == "local-chain" ? 1 : iterations
      waits = records
      for (field = 1; field <= 30; ++field) value[field] = 0
      value[1] = run
      value[2] = variant
      value[3] = mode
      value[4] = 1
      value[5] = mode
      value[6] = iterations
      value[7] = int(ns * iterations)
      value[8] = sprintf("%.3f", ns)
      value[9] = iterations
      value[11] = iterations
      value[12] = records
      value[13] = checksum
      value[14] = checksum
      value[15] = waits
      value[17] = waits
      value[27] = 4096
      value[28] = 0
      value[29] = 2
      value[30] = 1
      line = value[1]
      for (field = 2; field <= 30; ++field)
        line = line OFS value[field]
      print line
    }
  ' >"$destination"
}

generate_timer() {
  destination=$1
  pairs=$2
  profile=$3
  awk -v pairs="$pairs" -v profile="$profile" '
    BEGIN {
      OFS = "\t"
      CONVFMT = OFMT = "%.17g"
      print "run\tvariant\tmode\tschema\tfamily\titerations\tbatch\t" \
            "required_bytes\tsupplied_bytes\tshort_rejected\t" \
            "elapsed_ns\tns_per_operation\tcompletions\t" \
            "expired_results\tcancelled_results\tmetric_expirations\t" \
            "metric_cancellations\tshutdown_cancellations\t" \
            "clock_failures\texpiry_batches\tmaximum_expiry_batch\t" \
            "backend_waits\tzero_timeout_waits\twake_requests\t" \
            "wake_calls\tcurrent\tcapacity\thigh_water\trejections\t" \
            "allocations\tdeallocations\tmap\tunmap\tadvice\t" \
            "residency\tlock\tunlock\tclock_calls\tchecksum\tstatus"
      emit_family("timer-expiry")
      emit_family("timer-cancel-half")
      emit_family("timer-backend-count")
    }

    function nanoseconds(variant, run,    value) {
      if (profile == "noisy") {
        value = run % 3 == 1 ? 50 : run % 3 == 2 ? 100 : 150
        return variant ~ /^candidate/ ? value * 1.02 : value
      }
      if (profile == "regression" && variant ~ /^candidate/) return 106
      return variant ~ /^candidate/ ? 102 : 100
    }

    function emit_family(mode,    run) {
      emit(0, "baseline-warmup", mode)
      emit(0, "candidate-warmup", mode)
      for (run = 1; run <= pairs; ++run) {
        if (run % 2) {
          emit(run, "baseline", mode)
          emit(run, "candidate", mode)
        } else {
          emit(run, "candidate", mode)
          emit(run, "baseline", mode)
        }
      }
    }

    function checksum() {
      return value[8] + value[13] + value[14] * 3 + value[15] * 5 + \
             value[16] * 7 + value[17] * 11 + value[18] * 13 + \
             value[19] * 17 + value[20] * 19 + value[21] * 23 + \
             value[22] * 29 + value[23] * 31 + value[24] * 37 + \
             value[25] * 41 + value[27] * 43 + value[28] * 47 + \
             value[38] * 53
    }

    function emit(run, variant, mode,    iterations, batch, blocks, ns, field, line) {
      iterations = 100000
      batch = 64
      blocks = int((iterations + batch - 1) / batch)
      ns = nanoseconds(variant, run == 0 ? 1 : run)
      for (field = 1; field <= 40; ++field) value[field] = 0
      value[1] = run
      value[2] = variant
      value[3] = mode
      value[4] = 1
      value[5] = mode
      value[6] = iterations
      value[7] = batch
      value[8] = 4096
      value[9] = 4096
      value[10] = 1
      value[11] = int(ns * iterations)
      value[12] = sprintf("%.3f", ns)
      value[13] = iterations
      value[27] = batch
      value[40] = 1
      if (mode == "timer-expiry") {
        value[14] = iterations
        value[16] = iterations
        value[20] = blocks
        value[21] = batch
        value[24] = iterations
        value[25] = iterations
        value[28] = batch
        value[38] = 2 * iterations + blocks
      } else if (mode == "timer-cancel-half") {
        value[14] = iterations / 2
        value[15] = iterations / 2
        value[16] = iterations / 2
        value[17] = iterations / 2
        value[20] = blocks
        value[21] = batch
        value[24] = iterations + iterations / 2
        value[25] = value[24]
        value[28] = batch
        value[38] = 2 * iterations + blocks
      } else {
        value[22] = iterations
        value[23] = iterations / 2
      }
      value[39] = checksum()
      line = value[1]
      for (field = 2; field <= 40; ++field)
        line = line OFS value[field]
      print line
    }
  ' >"$destination"
}

generate_observability() {
  destination=$1
  awk '
    BEGIN {
      OFS = "\t"
      CONVFMT = OFMT = "%.17g"
      print "run\tvariant\tmode\tschema\trecord\tepoch\tname\t" \
            "metrics_enabled\titerations\telapsed_ns\t" \
            "operations_per_second\tp50_ns\tp95_ns\tp99_ns\tcurrent\t" \
            "capacity\thigh_water\trejections\tfailures\tfallbacks\t" \
            "planned_capacity\tmargin\tbound\tviolations\tallocations\t" \
            "deallocations\tmaps\tunmaps\tadvice\tminor_faults\t" \
            "major_faults\tmaximum_rss\tchecksum\tstatus\terror\tstage\t" \
            "budget\tlane\tfallback_lane\trecovered\tresource_mappings\t" \
            "resource_syscalls\tmargin_percent"

      plan_count = split("backing_bytes virtual_bytes committed_bytes " \
          "metadata_bytes stack_bytes object_count slot_count " \
          "internal_kernel_handles external_kernel_admissions " \
          "admitted_slots admitted_internal_kernel_handles " \
          "admitted_external_kernel_admissions supplied_backing_bytes",
          plan_name, " ")
      plan_value["backing_bytes"] = 4654272
      plan_value["virtual_bytes"] = 32768
      plan_value["committed_bytes"] = 3045904
      plan_value["metadata_bytes"] = 19448
      plan_value["stack_bytes"] = 1572864
      plan_value["object_count"] = 282
      plan_value["slot_count"] = 48227
      plan_value["internal_kernel_handles"] = 2
      plan_value["external_kernel_admissions"] = 32
      plan_value["admitted_slots"] = 48227
      plan_value["admitted_internal_kernel_handles"] = 2
      plan_value["admitted_external_kernel_admissions"] = 32
      plan_value["supplied_backing_bytes"] = 4654272

      resource_count = split("executor_shared_queue executor_local_deques " \
          "executor_inboxes executor_destroy_fast_lanes " \
          "executor_destroy_waiter_lanes reactor_post_queue " \
          "reactor_destroy_queue reactor_descriptors reactor_operations " \
          "reactor_timers reactor_duplicated_descriptors " \
          "reactor_backend_registry static_reservations frame_domains " \
          "parallel_workspaces task_scopes task_groups channels strands",
          resource_name, " ")
      capacities = "1024 128 128 8192 8192 1024 4096 8 16 32 16 16 " \
                   "24576 304 32 32 32 64 256"
      split(capacities, capacity, " ")
      highs = "1 32 0 34 0 1 1 2 1 32 1 1 24576 165 32 32 32 1 1"
      split(highs, high_water, " ")
      current[13] = 24576
      current[15] = 32

      frame_capacity[0] = 16
      frame_capacity[1] = 16
      frame_capacity[2] = 256
      frame_capacity[3] = 16
      frame_high[0] = 0
      frame_high[1] = 0
      frame_high[2] = 160
      frame_high[3] = 5
      frame_bytes[0] = 256
      frame_bytes[1] = 1024
      frame_bytes[2] = 4096
      frame_bytes[3] = 16384

      event_count = split("executor_accepted_posts executor_targeted_posts " \
          "executor_inline_dispatches executor_executed_tasks " \
          "executor_successful_steals executor_park_announcements " \
          "executor_futex_waits executor_wake_requests " \
          "executor_wake_syscalls executor_wake_misses " \
          "executor_post_rejections reactor_wake_requests " \
          "reactor_wake_syscalls reactor_wake_drain_syscalls " \
          "reactor_backend_wait_syscalls reactor_registry_change_syscalls " \
          "reactor_registry_add_records reactor_registry_modify_records " \
          "reactor_registry_delete_records reactor_duplicate_syscalls " \
          "reactor_duplicate_close_syscalls reactor_validation_syscalls " \
          "reactor_data_read_syscalls reactor_data_write_syscalls " \
          "reactor_completion_posts reactor_registry_probes " \
          "reactor_speculative_attempts reactor_speculative_hits " \
          "reactor_speculative_misses timer_expirations timer_cancellations " \
          "timer_shutdown_cancellations timer_clock_failures " \
          "timer_expiry_batches timer_maximum_expiry_batch " \
          "timer_backend_waits timer_zero_timeout_waits timer_wake_requests",
          event_name, " ")

      emit_invocation("metrics-off-warmup", 0)
      emit_invocation("metrics-on-warmup", 1)
    }

    function reset(    field) {
      for (field = 1; field <= 43; ++field) value[field] = 0
      value[1] = 0
      value[2] = invocation_variant
      value[3] = "smoke"
      value[4] = 1
      value[8] = invocation_metrics
      value[11] = "0.000"
      value[34] = 1
      value[43] = "0.000000"
    }

    function output(record, epoch, name,    field, line) {
      value[5] = record
      value[6] = epoch
      value[7] = name
      line = value[1]
      for (field = 2; field <= 43; ++field)
        line = line OFS value[field]
      print line
    }

    function workload(epoch, name, iterations, current_value, rejections, checksum_value) {
      reset()
      value[9] = iterations
      value[15] = current_value
      value[18] = rejections
      value[33] = checksum_value
      output("workload", epoch, name)
    }

    function resource(epoch, idx,    name, cap, high, cur, margin, bound, rejection) {
      name = resource_name[idx]
      cap = capacity[idx]
      high = high_water[idx]
      cur = current[idx] + 0
      margin = cap - high
      bound = idx >= 2 && idx <= 5 ? 1 : 0
      rejection = name == "reactor_timers" ? 1 : 0
      reset()
      value[15] = cur
      value[16] = cap
      value[17] = high
      value[18] = rejection
      value[21] = cap
      value[22] = margin
      value[23] = bound
      value[43] = sprintf("%.6f", margin * 100 / cap)
      output("resource", epoch, name)
    }

    function event_count_for(name) {
      if (name == "timer_expirations") return 1
      if (name == "timer_cancellations") return 32
      if (name == "timer_shutdown_cancellations" ||
          name == "timer_clock_failures") return 0
      if (name == "timer_expiry_batches" ||
          name == "timer_maximum_expiry_batch" ||
          name == "timer_backend_waits" ||
          name == "timer_zero_timeout_waits" ||
          name == "timer_wake_requests") return 1
      if (!invocation_metrics) return 0
      if (name == "executor_accepted_posts" ||
          name == "executor_executed_tasks") return 10
      if (name == "executor_inline_dispatches") return 32
      if (name == "executor_park_announcements" ||
          name == "executor_wake_requests") return 5
      if (name == "executor_futex_waits" ||
          name == "executor_wake_syscalls") return 4
      if (name == "executor_wake_misses") return 1
      if (name == "reactor_wake_requests") return 2
      if (name == "reactor_wake_syscalls") return 1
      if (name == "reactor_wake_drain_syscalls") return 2
      if (name == "reactor_backend_wait_syscalls") return 10
      if (name == "reactor_registry_change_syscalls" ||
          name == "reactor_validation_syscalls" ||
          name == "reactor_registry_probes") return 4
      if (name == "reactor_registry_add_records" ||
          name == "reactor_registry_delete_records" ||
          name == "reactor_duplicate_syscalls" ||
          name == "reactor_duplicate_close_syscalls" ||
          name == "reactor_completion_posts") return 2
      if (name == "reactor_data_read_syscalls" ||
          name == "reactor_data_write_syscalls") return 1
      return 0
    }

    function emit_invocation(variant, metrics,    idx, epoch, count, validation_name, validation_count, class, margin) {
      invocation_variant = variant
      invocation_metrics = metrics
      reset()
      value[9] = 1
      value[10] = 100
      value[11] = "10000000.000"
      value[12] = value[13] = value[14] = 10
      value[33] = 294
      output("summary", "steady", "mixed_runtime")

      reset()
      output("release", "wrapper_release", "borrowed_runtime_wrapper")
      workload("steady", "socket_transactions", 1, 0, 0, 1)
      workload("steady", "container_large_data_churn", 4, 100, 0, 100)
      workload("steady", "strand_exactly_once", 1, 1, 0, 1)
      workload("final", "socket_scalar_transactions", 1, 0, 0, 164)
      workload("final", "socket_vector_transactions", 0, 0, 0, 1)
      workload("steady", "timer_expirations", 1, 0, 0, 1)
      workload("steady", "structured_fanout", 192, 0, 0, 1152)
      workload("cancellation", "timer_storm", 32, 0, 1, 0)

      for (idx = 1; idx <= plan_count; ++idx) {
        reset()
        value[15] = plan_value[plan_name[idx]]
        value[21] = plan_value[plan_name[idx]]
        output("plan", "prepared", plan_name[idx])
      }

      reset()
      value[15] = 3
      value[16] = 3
      value[17] = 9
      value[21] = 9
      value[33] = 1
      output("lifecycle", "steady", "runtime_state")
      reset()
      value[15] = 1
      value[16] = 1
      output("lifecycle", "final", "observation_epoch")

      reset()
      value[15] = 98416
      value[16] = 262144
      value[17] = 98416
      value[21] = 262144
      value[22] = 163728
      value[43] = sprintf("%.6f", 163728 * 100 / 262144)
      output("resource", "steady", "algorithm_workspace_used")
      for (idx = 1; idx <= resource_count; ++idx)
        resource("steady", idx)
      for (idx = 1; idx <= resource_count; ++idx)
        resource("final", idx)

      split("memory resource_capacity resource_plan component_plan " \
            "component_bound_kinds", validation_name, " ")
      split("3 19 27 9 9", validation_count, " ")
      for (idx = 1; idx <= 5; ++idx) {
        reset()
        value[15] = validation_count[idx]
        if (validation_name[idx] == "component_bound_kinds") {
          value[16] = 9
          value[17] = 0
        }
        output("validation", "final", validation_name[idx])
      }

      for (class = 0; class < 4; ++class) {
        reset()
        margin = frame_capacity[class] - frame_high[class]
        value[9] = class
        value[16] = frame_capacity[class]
        value[17] = frame_high[class]
        value[21] = frame_capacity[class]
        value[22] = margin
        value[33] = frame_bytes[class]
        value[43] = sprintf("%.6f", margin * 100 / frame_capacity[class])
        output("frame_class", "steady", "frame_class")
      }

      for (idx = 1; idx <= event_count; ++idx) {
        count = event_count_for(event_name[idx])
        reset()
        value[9] = count
        value[33] = count
        output("event", "final", event_name[idx])
      }

      reset()
      value[9] = 1
      value[10] = 10
      value[15] = 1
      value[16] = 4096
      output("latency_sample", "steady", "task_edge")
    }
  ' >"$destination"
}

cliff_valid=$work/cliff-valid.tsv
generate_cliff "$cliff_valid" 15 stable
expect_pass cliff_valid awk -f "$cliff_analyzer" "$cliff_valid"
require_rows cliff_passes 22 \
  '$5 == "candidate-over-baseline" && $12 == "pass"' \
  "$work/cliff_valid.out"

awk 'NR == 1 { sub(/^run/, "Run") } { print }' "$cliff_valid" \
  >"$work/cliff-header.tsv"
expect_reject cliff_header awk -f "$cliff_analyzer" "$work/cliff-header.tsv"
awk 'NR == 4 { print; print; next } { print }' "$cliff_valid" \
  >"$work/cliff-duplicate.tsv"
expect_reject cliff_duplicate awk -f "$cliff_analyzer" \
  "$work/cliff-duplicate.tsv"
awk 'NR != 5 { print }' "$cliff_valid" >"$work/cliff-missing.tsv"
expect_reject cliff_missing_pair awk -f "$cliff_analyzer" \
  "$work/cliff-missing.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" && $3 == "frame-64" {
    $6 = 999999; changed = 1
  }
  { print }
' "$cliff_valid" >"$work/cliff-iterations.tsv"
expect_reject cliff_iterations awk -f "$cliff_analyzer" \
  "$work/cliff-iterations.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" && $3 == "frame-64" {
    $34 = $34 + 1; changed = 1
  }
  { print }
' "$cliff_valid" >"$work/cliff-checksum.tsv"
expect_reject cliff_checksum awk -f "$cliff_analyzer" \
  "$work/cliff-checksum.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" &&
      $3 == "reactor-read" && $7 == 64 {
    $18 = 17; changed = 1
  }
  { print }
' "$cliff_valid" >"$work/cliff-wakes.tsv"
expect_reject cliff_wake_threshold awk -f "$cliff_analyzer" \
  "$work/cliff-wakes.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" &&
      $3 == "reactor-read" && $7 == 1 {
    $19 = 2; changed = 1
  }
  { print }
' "$cliff_valid" >"$work/cliff-ready-backend-wait.tsv"
expect_reject cliff_ready_backend_wait awk -f "$cliff_analyzer" \
  "$work/cliff-ready-backend-wait.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  $3 == "reactor-read" || $3 == "reactor-write" { $19 = 1 }
  { print }
' "$cliff_valid" >"$work/cliff-ready-post-completion-wait.tsv"
expect_pass cliff_ready_post_completion_wait awk -f "$cliff_analyzer" \
  "$work/cliff-ready-post-completion-wait.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" &&
      $3 == "reactor-miss-read" && $7 == 1 {
    $19 = 0; changed = 1
  }
  { print }
' "$cliff_valid" >"$work/cliff-missing-backend-wait.tsv"
expect_reject cliff_missing_backend_wait awk -f "$cliff_analyzer" \
  "$work/cliff-missing-backend-wait.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" &&
      $3 == "reactor-read" && $7 == 1 {
    $30 = 2 * $6 - 1; changed = 1
  }
  { print }
' "$cliff_valid" >"$work/cliff-registry-probes.tsv"
expect_reject cliff_registry_probe_lower_bound awk -f "$cliff_analyzer" \
  "$work/cliff-registry-probes.tsv"

generate_cliff "$work/cliff-regression.tsv" 15 regression
expect_pass cliff_regression awk -f "$cliff_analyzer" \
  "$work/cliff-regression.tsv"
require_rows cliff_regression_decisions 22 \
  '$5 == "candidate-over-baseline" && $12 == "fail"' \
  "$work/cliff_regression.out"
generate_cliff "$work/cliff-noisy-15.tsv" 15 noisy
expect_pass cliff_noisy_15 awk -f "$cliff_analyzer" \
  "$work/cliff-noisy-15.tsv"
require_rows cliff_extensions 22 \
  '$5 == "candidate-over-baseline" && $12 == "extend-to-30"' \
  "$work/cliff_noisy_15.out"
generate_cliff "$work/cliff-noisy-30.tsv" 30 noisy
expect_pass cliff_noisy_30 awk -f "$cliff_analyzer" \
  "$work/cliff-noisy-30.tsv"
require_rows cliff_noisy_failure 21 \
  '$5 == "candidate-over-baseline" && $12 == "fail-noisy"' \
  "$work/cliff_noisy_30.out"
require_rows cliff_oversize_information 1 \
  '$2 == "frame-oversize" && $5 == "candidate-over-baseline" &&
   $12 == "informational-exact-only"' "$work/cliff_noisy_30.out"

asymptotics_valid=$work/asymptotics-valid.tsv
generate_asymptotics "$asymptotics_valid" 15 stable
expect_pass asymptotics_valid awk -f "$asymptotics_analyzer" \
  "$asymptotics_valid"
require_rows asymptotics_passes 10 \
  '$5 == "candidate-over-baseline" && $12 == "pass"' \
  "$work/asymptotics_valid.out"
awk 'NR == 1 { sub(/^run/, "Run") } { print }' "$asymptotics_valid" \
  >"$work/asymptotics-header.tsv"
expect_reject asymptotics_header awk -f "$asymptotics_analyzer" \
  "$work/asymptotics-header.tsv"
awk 'NR == 4 { first = $0; next }
     NR == 5 { print; print first; next }
     { print }
' "$asymptotics_valid" >"$work/asymptotics-pair-order.tsv"
expect_reject asymptotics_pair_order awk -f "$asymptotics_analyzer" \
  "$work/asymptotics-pair-order.tsv"
awk 'NR != 5 { print }' "$asymptotics_valid" \
  >"$work/asymptotics-missing.tsv"
expect_reject asymptotics_missing_pair awk -f "$asymptotics_analyzer" \
  "$work/asymptotics-missing.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" && $3 == "chain-erase" {
    $14 = $14 + 1; changed = 1
  }
  { print }
' "$asymptotics_valid" >"$work/asymptotics-chain-return.tsv"
expect_reject asymptotics_chain_return_exactness awk \
  -f "$asymptotics_analyzer" "$work/asymptotics-chain-return.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" &&
      $3 == "page-distribution" && $6 == 8 {
    $19 = 3; changed = 1
  }
  { print }
' "$asymptotics_valid" >"$work/asymptotics-page-zones.tsv"
expect_reject asymptotics_page_zone_floor awk -f "$asymptotics_analyzer" \
  "$work/asymptotics-page-zones.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" &&
      $3 == "page-distribution" {
    $20 = 0; changed = 1
  }
  { print }
' "$asymptotics_valid" >"$work/asymptotics-page-scans.tsv"
expect_reject asymptotics_page_scan_exactness awk -f "$asymptotics_analyzer" \
  "$work/asymptotics-page-scans.tsv"
generate_asymptotics "$work/asymptotics-regression.tsv" 15 regression
expect_pass asymptotics_regression awk -f "$asymptotics_analyzer" \
  "$work/asymptotics-regression.tsv"
require_rows asymptotics_regression_decisions 10 \
  '$5 == "candidate-over-baseline" && $12 == "fail"' \
  "$work/asymptotics_regression.out"
generate_asymptotics "$work/asymptotics-noisy-15.tsv" 15 noisy
expect_pass asymptotics_noisy_15 awk -f "$asymptotics_analyzer" \
  "$work/asymptotics-noisy-15.tsv"
require_rows asymptotics_extensions 10 \
  '$5 == "candidate-over-baseline" && $12 == "extend-to-30"' \
  "$work/asymptotics_noisy_15.out"
generate_asymptotics "$work/asymptotics-stable-30.tsv" 30 stable
expect_reject asymptotics_unnecessary_extension awk \
  -f "$asymptotics_analyzer" "$work/asymptotics-stable-30.tsv"
generate_asymptotics "$work/asymptotics-noisy-30.tsv" 30 noisy
expect_pass asymptotics_noisy_30 awk -f "$asymptotics_analyzer" \
  "$work/asymptotics-noisy-30.tsv"
require_rows asymptotics_noisy_information 10 \
  '$5 == "candidate-over-baseline" && $12 == "informational-noisy"' \
  "$work/asymptotics_noisy_30.out"

wse_valid=$work/wse-valid.tsv
generate_wse "$wse_valid" 15 stable
expect_pass wse_valid awk -v producer_cpu=0 -v worker_cpu=2 \
  -f "$wse_analyzer" "$wse_valid"
require_rows wse_passes 2 \
  '$4 == "candidate-over-baseline" && $11 == "pass"' \
  "$work/wse_valid.out"
awk 'NR == 1 { sub(/^run/, "Run") } { print }' "$wse_valid" \
  >"$work/wse-header.tsv"
expect_reject wse_header awk -v producer_cpu=0 -v worker_cpu=2 \
  -f "$wse_analyzer" "$work/wse-header.tsv"
awk 'NR == 4 { print; print; next } { print }' "$wse_valid" \
  >"$work/wse-duplicate.tsv"
expect_reject wse_duplicate awk -v producer_cpu=0 -v worker_cpu=2 \
  -f "$wse_analyzer" "$work/wse-duplicate.tsv"
awk 'NR != 5 { print }' "$wse_valid" >"$work/wse-missing.tsv"
expect_reject wse_missing_pair awk -v producer_cpu=0 -v worker_cpu=2 \
  -f "$wse_analyzer" "$work/wse-missing.tsv"
awk -F '\t' 'BEGIN { OFS = "\t"; CONVFMT = "%.17g" }
  !changed && $1 == 1 && $2 == "baseline" && $3 == "local-chain" {
    $13 = sprintf("%.0f", $13 + 1); changed = 1
  }
  { print }
' "$wse_valid" >"$work/wse-checksum.tsv"
expect_reject wse_checksum awk -v producer_cpu=0 -v worker_cpu=2 \
  -f "$wse_analyzer" "$work/wse-checksum.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" && $3 == "park-wake" {
    $17 = 99999; changed = 1
  }
  { print }
' "$wse_valid" >"$work/wse-wakes.tsv"
expect_reject wse_wake_exactness awk -v producer_cpu=0 -v worker_cpu=2 \
  -f "$wse_analyzer" "$work/wse-wakes.tsv"
generate_wse "$work/wse-regression.tsv" 15 regression
expect_pass wse_regression awk -v producer_cpu=0 -v worker_cpu=2 \
  -f "$wse_analyzer" "$work/wse-regression.tsv"
require_rows wse_regression_decisions 2 \
  '$4 == "candidate-over-baseline" && $11 == "fail"' \
  "$work/wse_regression.out"
generate_wse "$work/wse-noisy-15.tsv" 15 noisy
expect_pass wse_noisy_15 awk -v producer_cpu=0 -v worker_cpu=2 \
  -f "$wse_analyzer" "$work/wse-noisy-15.tsv"
require_rows wse_extensions 2 \
  '$4 == "candidate-over-baseline" && $11 == "extend-to-30"' \
  "$work/wse_noisy_15.out"
generate_wse "$work/wse-noisy-30.tsv" 30 noisy
expect_pass wse_noisy_30 awk -v producer_cpu=0 -v worker_cpu=2 \
  -f "$wse_analyzer" "$work/wse-noisy-30.tsv"
require_rows wse_noisy_failures 2 \
  '$4 == "candidate-over-baseline" && $11 == "fail-noisy"' \
  "$work/wse_noisy_30.out"

timer_valid=$work/timer-valid.tsv
generate_timer "$timer_valid" 15 stable
expect_pass timer_valid awk -f "$timer_analyzer" "$timer_valid"
require_rows timer_passes 3 \
  '$4 == "candidate-over-baseline" && $11 == "pass"' \
  "$work/timer_valid.out"
awk 'NR == 1 { sub(/^run/, "Run") } { print }' "$timer_valid" \
  >"$work/timer-header.tsv"
expect_reject timer_header awk -f "$timer_analyzer" "$work/timer-header.tsv"
awk 'NR == 2 { first = $0; next }
     NR == 3 { print; print first; next }
     { print }
' "$timer_valid" >"$work/timer-warmup-order.tsv"
expect_reject timer_warmup_order awk -f "$timer_analyzer" \
  "$work/timer-warmup-order.tsv"
awk 'NR == 4 { first = $0; next }
     NR == 5 { print; print first; next }
     { print }
' "$timer_valid" >"$work/timer-pair-order.tsv"
expect_reject timer_pair_order awk -f "$timer_analyzer" \
  "$work/timer-pair-order.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  NR == 4 { $1 = 2 }
  { print }
' "$timer_valid" >"$work/timer-run-order.tsv"
expect_reject timer_run_order awk -f "$timer_analyzer" \
  "$work/timer-run-order.tsv"
awk 'NR == 4 { print; print; next } { print }' "$timer_valid" \
  >"$work/timer-duplicate.tsv"
expect_reject timer_duplicate awk -f "$timer_analyzer" \
  "$work/timer-duplicate.tsv"
awk 'NR != 5 { print }' "$timer_valid" >"$work/timer-missing.tsv"
expect_reject timer_missing_pair awk -f "$timer_analyzer" \
  "$work/timer-missing.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" && $3 == "timer-expiry" {
    $6 = 99999; changed = 1
  }
  { print }
' "$timer_valid" >"$work/timer-iterations.tsv"
expect_reject timer_iterations awk -f "$timer_analyzer" \
  "$work/timer-iterations.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" && $3 == "timer-expiry" {
    $39 = $39 + 1; changed = 1
  }
  { print }
' "$timer_valid" >"$work/timer-checksum.tsv"
expect_reject timer_checksum awk -f "$timer_analyzer" \
  "$work/timer-checksum.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $1 == 1 && $2 == "baseline" && $3 == "timer-expiry" {
    $25 = $25 - 1; changed = 1
  }
  { print }
' "$timer_valid" >"$work/timer-wakes.tsv"
expect_reject timer_wake_exactness awk -f "$timer_analyzer" \
  "$work/timer-wakes.tsv"
generate_timer "$work/timer-regression.tsv" 15 regression
expect_pass timer_regression awk -f "$timer_analyzer" \
  "$work/timer-regression.tsv"
require_rows timer_regression_decisions 3 \
  '$4 == "candidate-over-baseline" && $11 == "fail"' \
  "$work/timer_regression.out"
generate_timer "$work/timer-noisy-15.tsv" 15 noisy
expect_pass timer_noisy_15 awk -f "$timer_analyzer" \
  "$work/timer-noisy-15.tsv"
require_rows timer_extensions 3 \
  '$4 == "candidate-over-baseline" && $11 == "extend-to-30"' \
  "$work/timer_noisy_15.out"
generate_timer "$work/timer-stable-30.tsv" 30 stable
expect_reject timer_unnecessary_extension awk -f "$timer_analyzer" \
  "$work/timer-stable-30.tsv"
generate_timer "$work/timer-noisy-30.tsv" 30 noisy
expect_pass timer_noisy_30 awk -f "$timer_analyzer" \
  "$work/timer-noisy-30.tsv"
require_rows timer_noisy_information 3 \
  '$4 == "candidate-over-baseline" && $11 == "informational-noisy"' \
  "$work/timer_noisy_30.out"

observability_valid=$work/observability-valid.tsv
generate_observability "$observability_valid"
expect_pass observability_valid awk -v smoke_only=1 \
  -f "$observability_validator" "$observability_valid"
require_rows observability_data_rows 1 \
  '$2 == "data_rows" && $3 == 224 && $4 == 224 && $5 == "pass"' \
  "$work/observability_valid.out"
awk 'NR == 1 { sub(/^run/, "Run") } { print }' "$observability_valid" \
  >"$work/observability-header.tsv"
expect_reject observability_header awk -v smoke_only=1 \
  -f "$observability_validator" "$work/observability-header.tsv"
awk 'NR == 2 { first = $0; next }
     { print }
     END { print first }
' "$observability_valid" >"$work/observability-reordered.tsv"
expect_reject observability_reordered_invocation awk -v smoke_only=1 \
  -f "$observability_validator" "$work/observability-reordered.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !removed && $5 == "event" && $7 == "executor_accepted_posts" {
    removed = 1; next
  }
  { print }
' "$observability_valid" >"$work/observability-missing.tsv"
expect_reject observability_missing_topology awk -v smoke_only=1 \
  -f "$observability_validator" "$work/observability-missing.tsv"
awk -F '\t' '
  { print }
  !copied && $5 == "latency_sample" { print; copied = 1 }
' "$observability_valid" >"$work/observability-duplicate.tsv"
expect_reject observability_duplicate_latency awk -v smoke_only=1 \
  -f "$observability_validator" "$work/observability-duplicate.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $5 == "workload" && $7 == "container_large_data_churn" {
    $33 = $33 + 1; changed = 1
  }
  { print }
' "$observability_valid" >"$work/observability-checksum.tsv"
expect_reject observability_checksum awk -v smoke_only=1 \
  -f "$observability_validator" "$work/observability-checksum.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $2 == "metrics-on-warmup" && $5 == "event" &&
      $7 == "executor_wake_requests" {
    $9 = 6; $33 = 6; changed = 1
  }
  { print }
' "$observability_valid" >"$work/observability-wakes.tsv"
expect_reject observability_wake_equation awk -v smoke_only=1 \
  -f "$observability_validator" "$work/observability-wakes.tsv"
awk -F '\t' 'BEGIN { OFS = "\t" }
  $5 == "resource" && $7 == "executor_local_deques" { $17 = 10 }
  $5 == "resource" && $7 == "executor_destroy_fast_lanes" { $17 = 33 }
  $5 == "resource" && $7 == "task_scopes" { $17 = 31 }
  $5 == "resource" &&
      ($7 == "executor_local_deques" ||
       $7 == "executor_destroy_fast_lanes" || $7 == "task_scopes") {
    $22 = $16 - $17
    $43 = sprintf("%.6f", $22 * 100 / $16)
  }
  { print }
' "$observability_valid" >"$work/observability-concurrent-peaks.tsv"
expect_pass observability_concurrent_nonmaximal_peaks awk -v smoke_only=1 \
  -f "$observability_validator" \
  "$work/observability-concurrent-peaks.tsv"
for resource in executor_local_deques executor_destroy_fast_lanes task_scopes; do
  awk -F '\t' -v resource="$resource" 'BEGIN { OFS = "\t" }
    $5 == "resource" && $7 == resource {
      $17 = 0
      $22 = $16
      $43 = "100.000000"
    }
    { print }
  ' "$observability_valid" >"$work/observability-unused-$resource.tsv"
  expect_reject "observability_unused_$resource" awk -v smoke_only=1 \
    -f "$observability_validator" \
    "$work/observability-unused-$resource.tsv"
done
awk -F '\t' 'BEGIN { OFS = "\t" }
  !changed && $5 == "workload" && $7 == "structured_fanout" {
    $9 = 191
    changed = 1
  }
  { print }
' "$observability_valid" >"$work/observability-fanout.tsv"
expect_reject observability_structured_fanout_exactness awk -v smoke_only=1 \
  -f "$observability_validator" "$work/observability-fanout.tsv"

printf '%s\n' \
  "PASS: runtime benchmark analyzers accept canonical evidence and reject structural, exactness, ordering, extension, regression, and noise-policy mutations"
