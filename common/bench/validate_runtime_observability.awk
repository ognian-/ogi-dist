# Structural validator for the raw output produced by
# run_runtime_observability.sh.  This is intentionally independent of the
# distribution/threshold analyzer: it treats every benchmark invocation as a
# small evidence document and rejects missing, duplicate, unexpected, or
# internally inconsistent facts.

BEGIN {
  FS = OFS = "\t"

  if (smoke_only == 1 && expected_pairs == "") expected_pairs = 0
  if ((smoke_only != "" && smoke_only != 0 && smoke_only != 1) ||
      (smoke_only != 1 && expected_pairs !~ /^[1-9][0-9]*$/)) {
    reject("expected_pairs must be a positive integer")
    setup_failed = 1
  }

  expected_header = \
      "run\tvariant\tmode\tschema\trecord\tepoch\tname\tmetrics_enabled" \
      "\titerations\telapsed_ns\toperations_per_second\tp50_ns\tp95_ns" \
      "\tp99_ns\tcurrent\tcapacity\thigh_water\trejections\tfailures" \
      "\tfallbacks\tplanned_capacity\tmargin\tbound\tviolations" \
      "\tallocations\tdeallocations\tmaps\tunmaps\tadvice\tminor_faults" \
      "\tmajor_faults\tmaximum_rss\tchecksum\tstatus\terror\tstage" \
      "\tbudget\tlane\tfallback_lane\trecovered\tresource_mappings" \
      "\tresource_syscalls\tmargin_percent"
  header_count = split(expected_header, header_field, "\t")

  resource_count = split( \
      "executor_shared_queue executor_local_deques executor_inboxes " \
      "executor_destroy_fast_lanes executor_destroy_waiter_lanes " \
      "reactor_post_queue reactor_destroy_queue reactor_descriptors " \
      "reactor_operations reactor_timers reactor_duplicated_descriptors " \
      "reactor_backend_registry static_reservations frame_domains " \
      "parallel_workspaces task_scopes task_groups channels strands", list,
      " ")
  for (i = 1; i <= resource_count; ++i) {
    resource_name[i] = list[i]
    is_resource[list[i]] = 1
  }

  resource_capacity["executor_shared_queue"] = 1024
  resource_capacity["executor_local_deques"] = 128
  resource_capacity["executor_inboxes"] = 128
  resource_capacity["executor_destroy_fast_lanes"] = 8192
  resource_capacity["executor_destroy_waiter_lanes"] = 8192
  resource_capacity["reactor_post_queue"] = 1024
  resource_capacity["reactor_destroy_queue"] = 4096
  resource_capacity["reactor_descriptors"] = 8
  resource_capacity["reactor_operations"] = 16
  resource_capacity["reactor_timers"] = 32
  resource_capacity["reactor_duplicated_descriptors"] = 16
  resource_capacity["reactor_backend_registry"] = 16
  resource_capacity["static_reservations"] = 24576
  resource_capacity["frame_domains"] = 304
  resource_capacity["parallel_workspaces"] = 32
  resource_capacity["task_scopes"] = 32
  resource_capacity["task_groups"] = 32
  resource_capacity["channels"] = 64
  resource_capacity["strands"] = 256

  resource_bound["executor_local_deques"] = 1
  resource_bound["executor_inboxes"] = 1
  resource_bound["executor_destroy_fast_lanes"] = 1
  resource_bound["executor_destroy_waiter_lanes"] = 1

  plan_count = split( \
      "backing_bytes virtual_bytes committed_bytes metadata_bytes " \
      "stack_bytes object_count slot_count internal_kernel_handles " \
      "external_kernel_admissions admitted_slots " \
      "admitted_internal_kernel_handles " \
      "admitted_external_kernel_admissions supplied_backing_bytes", list,
      " ")
  for (i = 1; i <= plan_count; ++i) plan_name[i] = list[i]

  # These are the exact requirements of make_representative_plan().  Keeping
  # them independent of the benchmark catches a stale binary or a benchmark
  # which merely reports the same incorrect value in "actual" and "planned".
  plan_expected["backing_bytes"] = "4654272"
  plan_expected["virtual_bytes"] = "32768"
  plan_expected["committed_bytes"] = "3045904"
  plan_expected["metadata_bytes"] = "19448"
  plan_expected["stack_bytes"] = "1572864"
  plan_expected["object_count"] = "282"
  plan_expected["slot_count"] = "48227"
  plan_expected["internal_kernel_handles"] = "2"
  plan_expected["external_kernel_admissions"] = "32"
  plan_expected["admitted_slots"] = "48227"
  plan_expected["admitted_internal_kernel_handles"] = "2"
  plan_expected["admitted_external_kernel_admissions"] = "32"
  plan_expected["supplied_backing_bytes"] = "4654272"

  workload_count = split( \
      "socket_transactions container_large_data_churn strand_exactly_once " \
      "socket_scalar_transactions socket_vector_transactions " \
      "timer_expirations structured_fanout timer_storm", list, " ")
  for (i = 1; i <= workload_count; ++i) workload_name[i] = list[i]

  event_count = split( \
      "executor_accepted_posts executor_targeted_posts " \
      "executor_inline_dispatches executor_executed_tasks " \
      "executor_successful_steals executor_park_announcements " \
      "executor_futex_waits executor_wake_requests executor_wake_syscalls " \
      "executor_wake_misses executor_post_rejections reactor_wake_requests " \
      "reactor_wake_syscalls reactor_wake_drain_syscalls " \
      "reactor_backend_wait_syscalls reactor_registry_change_syscalls " \
      "reactor_registry_add_records reactor_registry_modify_records " \
      "reactor_registry_delete_records " \
      "reactor_duplicate_syscalls reactor_duplicate_close_syscalls " \
      "reactor_validation_syscalls reactor_data_read_syscalls " \
      "reactor_data_write_syscalls reactor_completion_posts " \
      "reactor_registry_probes reactor_speculative_attempts " \
      "reactor_speculative_hits reactor_speculative_misses " \
      "timer_expirations timer_cancellations timer_shutdown_cancellations " \
      "timer_clock_failures timer_expiry_batches timer_maximum_expiry_batch " \
      "timer_backend_waits timer_zero_timeout_waits timer_wake_requests",
      list, " ")
  for (i = 1; i <= event_count; ++i) {
    event_name[i] = list[i]
    is_event[list[i]] = 1
    if (list[i] ~ /^(executor|reactor)_/) gated_event[list[i]] = 1
  }

  trace_count = split( \
      "syscall_entries prctl_markers mmap mremap brk madvise mlock mlock2 " \
      "munlock munmap futex epoll_wait_family epoll_ctl", list, " ")
  for (i = 1; i <= trace_count; ++i) {
    trace_name[i] = list[i]
    is_trace[list[i]] = 1
  }
  backing_trace_count = split( \
      "mmap mremap brk madvise mlock mlock2 munlock munmap", list, " ")
  for (i = 1; i <= backing_trace_count; ++i) {
    backing_trace_name[i] = list[i]
    backing_trace[list[i]] = 1
  }

  frame_capacity[0] = 16
  frame_capacity[1] = 16
  frame_capacity[2] = 256
  frame_capacity[3] = 16
  frame_bytes[0] = 256
  frame_bytes[1] = 1024
  frame_bytes[2] = 4096
  frame_bytes[3] = 16384
  frame_steady_high_water[0] = 0
  frame_steady_high_water[1] = 0
  frame_steady_high_water[2] = 160
  frame_steady_high_water[3] = 5

  # A drained representative runtime retains only its deliberate lifetime
  # reservations.  Other current counts must be zero in both observed epochs.
  resource_steady_current["static_reservations"] = 24576
  resource_steady_current["parallel_workspaces"] = 32
  for (i = 1; i <= resource_count; ++i) {
    name = resource_name[i]
    if (!(name in resource_steady_current)) resource_steady_current[name] = 0
  }

  # Fixed workload activity which is independent of scheduling. Queue, scope,
  # and per-worker destroy-lane aggregate peaks depend on whether workers drain
  # while the fixed workload is admitted, so they are intentionally checked
  # only for positive use below. Public admission saturation is covered by the
  # overload invocation; dedicated destroy-queue tests cover its lane bounds.
  resource_exact_high_water["executor_inboxes"] = 0
  resource_exact_high_water["executor_destroy_waiter_lanes"] = 0
  resource_exact_high_water["reactor_descriptors"] = 2
  resource_exact_high_water["reactor_timers"] = 32
  resource_exact_high_water["reactor_duplicated_descriptors"] = 1
  resource_exact_high_water["reactor_backend_registry"] = 1
  resource_exact_high_water["static_reservations"] = 24576
  resource_exact_high_water["frame_domains"] = 165
  resource_exact_high_water["parallel_workspaces"] = 32
  resource_exact_high_water["task_groups"] = 32
  resource_exact_high_water["channels"] = 1
  resource_exact_high_water["strands"] = 1

  add_steady_topology("steady", 4096)
  add_steady_topology("smoke", -1)
  add_snapshot_topology()
  add_overload_topology()
  add_trace_topology("trace-steady", "seal_to_drain")
  add_trace_topology("trace-overload", "overload_to_drain")
  add_trace_topology("trace-snapshot", "snapshot_reader")
  add_overload_contract()

  if (!setup_failed) {
    add_invocation(0, "metrics-off-warmup", "smoke", "smoke", 0)
    add_invocation(0, "metrics-on-warmup", "smoke", "smoke", 1)
    if (smoke_only != 1) {
      for (i = 1; i <= expected_pairs; ++i) {
        add_invocation(i, "metrics-off", "steady", "steady", 0)
        add_invocation(i, "metrics-on", "steady", "steady", 1)
      }
      add_invocation(0, "snapshot-off-warmup", "snapshot", "snapshot", 0)
      add_invocation(0, "snapshot-on-warmup", "snapshot", "snapshot", 1)
      for (i = 1; i <= expected_pairs; ++i) {
        add_invocation(i, "snapshot-off", "snapshot", "snapshot", 0)
        add_invocation(i, "snapshot-on", "snapshot", "snapshot", 1)
      }
      add_invocation(1, "overload", "overload", "overload", 1)
      add_invocation(1, "native-trace-steady", "trace", "trace-steady", 1)
      add_invocation(1, "native-trace-overload", "trace", "trace-overload", 1)
      add_invocation(1, "native-trace-snapshot", "trace", "trace-snapshot", 1)
    }
  }
}

function reject(message) {
  ++failures
  if (failures <= 50)
    print "runtime-observability structural validation: " message \
        > "/dev/stderr"
  else if (failures == 51)
    print "runtime-observability structural validation: further errors " \
          "suppressed" > "/dev/stderr"
}

function invocation_key(run, variant, mode) {
  return run SUBSEP variant SUBSEP mode
}

function row_signature(record, epoch, name) {
  return record SUBSEP epoch SUBSEP name
}

function add_invocation(run, variant, mode, type, metrics, key) {
  key = invocation_key(run, variant, mode)
  expected_type[key] = type
  expected_metrics[key] = metrics
  invocation_label[key] = run "/" variant "/" mode
  expected_invocation[++expected_invocations] = key
}

function add_topology(type, record, epoch, name, count, signature) {
  signature = row_signature(record, epoch, name)
  expected_topology[type, signature] = count
  expected_signature[type, ++expected_signature_count[type]] = signature
  if (count > 0) expected_rows[type] += count
}

function add_steady_topology(type, latency_rows,    i) {
  add_topology(type, "summary", "steady", "mixed_runtime", 1)
  add_topology(type, "release", "wrapper_release",
               "borrowed_runtime_wrapper", 1)
  add_topology(type, "workload", "steady", "socket_transactions", 1)
  add_topology(type, "workload", "steady",
               "container_large_data_churn", 1)
  add_topology(type, "workload", "steady", "strand_exactly_once", 1)
  add_topology(type, "workload", "final",
               "socket_scalar_transactions", 1)
  add_topology(type, "workload", "final",
               "socket_vector_transactions", 1)
  add_topology(type, "workload", "steady", "timer_expirations", 1)
  add_topology(type, "workload", "steady", "structured_fanout", 1)
  add_topology(type, "workload", "cancellation", "timer_storm", 1)
  for (i = 1; i <= plan_count; ++i)
    add_topology(type, "plan", "prepared", plan_name[i], 1)
  add_topology(type, "lifecycle", "steady", "runtime_state", 1)
  add_topology(type, "lifecycle", "final", "observation_epoch", 1)
  add_topology(type, "resource", "steady",
               "algorithm_workspace_used", 1)
  add_topology(type, "validation", "final", "memory", 1)
  add_topology(type, "validation", "final", "resource_capacity", 1)
  add_topology(type, "validation", "final", "resource_plan", 1)
  add_topology(type, "validation", "final", "component_plan", 1)
  add_topology(type, "validation", "final", "component_bound_kinds", 1)
  add_topology(type, "frame_class", "steady", "frame_class", 4)
  for (i = 1; i <= event_count; ++i)
    add_topology(type, "event", "final", event_name[i], 1)
  add_topology(type, "latency_sample", "steady", "task_edge", latency_rows)
  for (i = 1; i <= resource_count; ++i) {
    add_topology(type, "resource", "steady", resource_name[i], 1)
    add_topology(type, "resource", "final", resource_name[i], 1)
  }
}

function add_snapshot_topology(    i) {
  add_topology("snapshot", "summary", "snapshot",
               "aggregate_snapshot_read", 1)
  for (i = 1; i <= resource_count; ++i)
    add_topology("snapshot", "resource", "snapshot", resource_name[i], 1)
  add_topology("snapshot", "frame_class", "snapshot", "frame_class", 4)
}

function add_overload_topology(    i, count) {
  count = split( \
      "aggregate_backing_bytes aggregate_slots " \
      "aggregate_internal_kernel_handles " \
      "aggregate_external_kernel_admissions aggregate_prepare_recovery " \
      "reactor_operation_backend_coupled reactor_backend_registry_coupled " \
      "reactor_descriptors reactor_timers channel parallel_workspace " \
      "task_scope task_group_index_set executor_local_fallback_source " \
      "executor_local_shared_route strand executor_inbox_fallback_source " \
      "executor_inbox_shared_route frame_class_256 frame_class_1024 " \
      "frame_class_4096 frame_class_16384 aggregate_plan_validation " \
      "task_scope_fresh_epoch task_group_fresh_epoch", list, " ")
  for (i = 1; i <= count; ++i) {
    overload_name[i] = list[i]
    add_topology("overload", "overload", "overload", list[i], 1)
  }
  overload_count = count
}

function add_trace_topology(type, epoch,    i) {
  for (i = 1; i <= trace_count; ++i)
    add_topology(type, "trace", epoch, trace_name[i], 1)
}

function add_overload_tuple(name, error, stage, budget, lane, fallback,
                            recovered) {
  overload_error[name] = error
  overload_stage[name] = stage
  overload_budget[name] = budget
  overload_lane[name] = lane
  overload_fallback[name] = fallback
  overload_recovered[name] = recovered
}

function add_overload_fixed(name, current, capacity, high_water, rejections) {
  overload_fixed[name] = 1
  overload_current[name] = current
  overload_capacity[name] = capacity
  overload_high_water[name] = high_water
  overload_rejections[name] = rejections
}

function add_overload_contract(    i, name) {
  for (i = 1; i <= overload_count; ++i)
    add_overload_tuple(overload_name[i], 10, 0, 0, 0, 0, 1)

  add_overload_tuple("aggregate_backing_bytes", 5, 2, 0, 0, 0, 1)
  add_overload_tuple("aggregate_slots", 6, 1, 1, 0, 0, 1)
  add_overload_tuple("aggregate_internal_kernel_handles", 10, 1, 2,
                     0, 0, 1)
  add_overload_tuple("aggregate_external_kernel_admissions", 10, 1, 3,
                     0, 0, 1)
  add_overload_tuple("aggregate_prepare_recovery", 0, 0, 0, 0, 0, 1)
  add_overload_tuple("task_group_index_set", 13, 0, 0, 0, 0, 1)
  add_overload_tuple("executor_local_fallback_source", 10, 0, 0, 1, 0, 1)
  add_overload_tuple("executor_local_shared_route", 10, 0, 0, 3, 1, 1)
  add_overload_tuple("executor_inbox_fallback_source", 10, 0, 0, 2, 0, 1)
  add_overload_tuple("executor_inbox_shared_route", 10, 0, 0, 3, 2, 1)
  add_overload_tuple("aggregate_plan_validation", 0, 0, 0, 0, 0, 0)
  add_overload_tuple("task_scope_fresh_epoch", 0, 0, 0, 0, 0, 1)
  add_overload_tuple("task_group_fresh_epoch", 0, 0, 0, 0, 0, 1)

  add_overload_fixed("reactor_operation_backend_coupled", 1, 1, 1, 1)
  add_overload_fixed("reactor_backend_registry_coupled", 1, 1, 1, 0)
  add_overload_fixed("reactor_descriptors", 2, 2, 2, 1)
  add_overload_fixed("reactor_timers", 2, 2, 2, 1)
  add_overload_fixed("channel", 2, 2, 2, 1)
  add_overload_fixed("parallel_workspace", 2, 2, 2, 0)
  add_overload_fixed("task_scope", 2, 2, 2, 1)
  add_overload_fixed("task_group_index_set", 2, 2, 2, 0)
  add_overload_fixed("executor_local_fallback_source", 4, 8, 4, 1)
  add_overload_fixed("executor_local_shared_route", 1024, 1024, 1024, 1)
  add_overload_fixed("strand", 256, 256, 256, 1)
  # Inbox high-water may already include an earlier targeted post; validate it
  # relationally below rather than baking scheduler history into the contract.
  add_overload_fixed("executor_inbox_fallback_source", 2, 4, -1, 1)
  add_overload_fixed("executor_inbox_shared_route", 1024, 1024, 1024, 1)
  add_overload_fixed("frame_class_256", 16, 16, 16, 1)
  add_overload_fixed("frame_class_1024", 16, 16, 16, 1)
  add_overload_fixed("frame_class_4096", 256, 256, 256, 1)
  add_overload_fixed("frame_class_16384", 16, 16, 16, 1)
  add_overload_fixed("aggregate_plan_validation", 27, 27, 0, 0)
  add_overload_fixed("task_scope_fresh_epoch", 2, 2, 2, 0)
  add_overload_fixed("task_group_fresh_epoch", 2, 2, 2, 0)
}

function canonical_unsigned(value) {
  return value == "0" || value ~ /^[1-9][0-9]*$/
}

function canonical_signed(value, rest) {
  if (substr(value, 1, 1) != "-") return canonical_unsigned(value)
  rest = substr(value, 2)
  return rest ~ /^[1-9][0-9]*$/
}

function canonical_fixed(value, digits, point, lhs, rhs) {
  point = index(value, ".")
  if (point == 0) return 0
  lhs = substr(value, 1, point - 1)
  rhs = substr(value, point + 1)
  return canonical_unsigned(lhs) && length(rhs) == digits &&
         rhs !~ /[^0-9]/
}

function permitted_nonzero(record, column) {
  if (record == "summary")
    return (column >= 9 && column <= 14) ||
           (column >= 25 && column <= 33)
  if (record == "release") return column >= 25 && column <= 29
  if (record == "workload")
    return column == 9 || column == 15 || column == 18 || column == 33
  if (record == "plan")
    return column == 15 || column == 21 || column == 22 ||
           column == 24 || column == 43
  if (record == "lifecycle")
    return (column >= 15 && column <= 17) || column == 21 ||
           column == 22 || column == 33
  if (record == "resource") return column >= 15 && column <= 24 ||
                                   column >= 41 && column <= 43
  if (record == "validation")
    return (column >= 15 && column <= 17) || column == 24
  if (record == "frame_class")
    return column == 9 || (column >= 15 && column <= 18) ||
           column == 21 || column == 22 || column == 33 ||
           (column >= 41 && column <= 43)
  if (record == "event" || record == "trace")
    return column == 9 || column == 33
  if (record == "latency_sample")
    return column == 9 || column == 10 || column == 15 || column == 16
  if (record == "overload")
    return column == 9 || (column >= 15 && column <= 18) ||
           column == 33 || (column >= 35 && column <= 40)
  return 0
}

function absolute(value) { return value < 0 ? -value : value }

function check_rate(iterations, elapsed, rate, label, expected) {
  if (elapsed <= 0) {
    reject(label ": elapsed_ns must be positive")
    return
  }
  expected = iterations * 1000000000.0 / elapsed
  if (absolute(rate - expected) > 0.0011)
    reject(label ": operations_per_second is not the independently " \
           "recomputed rate")
}

function check_margin(capacity, high_water, margin, percent, label, expected) {
  if (capacity < 0 || high_water < 0 || high_water > capacity) {
    reject(label ": invalid capacity/high-water relation")
    return
  }
  if (margin != capacity - high_water)
    reject(label ": margin does not equal capacity minus high-water")
  expected = capacity == 0 ? 0 : (capacity - high_water) * 100.0 / capacity
  if (absolute(percent - expected) > 0.0000011)
    reject(label ": margin_percent does not match the reported bound")
}

function validate_resource(inv, type, label, expected_bound, expected_current,
                           expected_rejections) {
  label = invocation_label[inv] "/resource/" $6 "/" $7
  if ($15 + 0 > $16 + 0 || $17 + 0 > $16 + 0 || $17 + 0 < $15 + 0)
    reject(label ": current/high-water exceeds capacity")
  if ($16 + 0 != $21 + 0)
    reject(label ": capacity differs from planned_capacity")
  if ($24 != "0") reject(label ": plan violations are nonzero")
  expected_bound = ($7 in resource_bound) ? resource_bound[$7] : 0
  if ($7 == "algorithm_workspace_used") expected_bound = 0
  if ($23 + 0 != expected_bound)
    reject(label ": wrong exact/conservative bound kind")
  check_margin($16 + 0, $17 + 0, $22 + 0, $43 + 0, label)
  if ($41 != "0" || $42 != "0")
    reject(label ": planned resource recorded a mapping/syscall fallback")

  if ($7 == "algorithm_workspace_used") {
    if ($15 != "98416" || $16 != "262144" || $17 != "98416")
      reject(label ": algorithm workspace capacity/high-water is wrong")
  } else {
    if (!($7 in is_resource))
      reject(label ": unknown observed resource")
    else if ($16 + 0 != resource_capacity[$7])
      reject(label ": resource capacity differs from the frozen plan")

    if (type == "steady" || type == "smoke") {
      if ($15 + 0 != resource_steady_current[$7])
        reject(label ": resource did not reach the fixed drained state")
      if (($7 in resource_exact_high_water) &&
          $17 + 0 != resource_exact_high_water[$7])
        reject(label ": deterministic workload high-water is wrong")
      if (($7 == "executor_shared_queue" ||
           $7 == "executor_local_deques" ||
           $7 == "executor_destroy_fast_lanes" ||
           $7 == "reactor_post_queue" ||
           $7 == "reactor_destroy_queue" ||
           $7 == "reactor_operations" ||
           $7 == "task_scopes") && $17 + 0 == 0)
        reject(label ": representative workload recorded no resource use")
      expected_rejections = $7 == "reactor_timers" ? 1 : 0
      if ($18 + 0 != expected_rejections || $19 != "0" || $20 != "0")
        reject(label ": rejection/failure/fallback attribution is wrong")
    }
  }

  if (type == "snapshot") {
    expected_current = 0
    if ($7 == "static_reservations") expected_current = 24576
    if ($7 == "frame_domains") expected_current = 128
    if ($15 + 0 != expected_current || $17 + 0 != expected_current)
      reject(label ": snapshot reader changed or misreported resource state")
    if ($18 != "0" || $19 != "0" || $20 != "0")
      reject(label ": idle snapshot has rejection/failure/fallback activity")
  }

  res_current[inv, $6, $7] = $15 + 0
  res_capacity[inv, $6, $7] = $16 + 0
  res_high_water[inv, $6, $7] = $17 + 0
  res_rejections[inv, $6, $7] = $18 + 0
  res_failures[inv, $6, $7] = $19 + 0
  res_fallbacks[inv, $6, $7] = $20 + 0
  res_planned[inv, $6, $7] = $21 + 0
  res_bound_kind[inv, $6, $7] = $23 + 0
  ++validated_resource_rows
}

function validate_frame(inv, type, label, class_index, expected_current) {
  label = invocation_label[inv] "/frame_class/" $6 "/" $9
  class_index = $9 + 0
  if (class_index < 0 || class_index > 3)
    reject(label ": frame class index is outside 0..3")
  if ((inv SUBSEP $6 SUBSEP class_index) in frame_seen)
    reject(label ": duplicate frame class index")
  frame_seen[inv, $6, class_index] = 1
  if ($16 + 0 != frame_capacity[class_index] ||
      $21 + 0 != frame_capacity[class_index] ||
      $33 + 0 != frame_bytes[class_index])
    reject(label ": frame class size/capacity differs from the frozen plan")
  if ($15 + 0 > $16 + 0 || $17 + 0 > $16 + 0 || $17 + 0 < $15 + 0)
    reject(label ": frame current/high-water exceeds capacity")
  if ($24 != "0" || $41 != "0" || $42 != "0")
    reject(label ": frame class has a violation or backing fallback")
  if ($18 != "0") reject(label ": representative frame class rejected")
  check_margin($16 + 0, $17 + 0, $22 + 0, $43 + 0, label)
  if (type == "steady" || type == "smoke") {
    if ($15 != "0") reject(label ": steady frame slots did not drain")
    if ($17 + 0 != frame_steady_high_water[class_index])
      reject(label ": frame high-water does not prove the fixed 160/5 " \
                   "reservation topology")
  }
  if (type == "snapshot") {
    expected_current = class_index == 2 ? 128 : 0
    if ($15 + 0 != expected_current || $17 + 0 != expected_current ||
        $18 != "0")
      reject(label ": snapshot frame state is not the fixed idle state")
  }
  ++validated_frame_rows
}

function validate_overload(inv, name, label, class_index) {
  name = $7
  label = invocation_label[inv] "/overload/" name
  if ($33 != $35)
    reject(label ": checksum does not echo the typed resource error")
  if ($35 + 0 != overload_error[name] ||
      $36 + 0 != overload_stage[name] ||
      $37 + 0 != overload_budget[name] ||
      $38 + 0 != overload_lane[name] ||
      $39 + 0 != overload_fallback[name] ||
      $40 + 0 != overload_recovered[name])
    reject(label ": typed error/stage/budget/lane/recovery tuple is wrong")

  if (name == "aggregate_backing_bytes" || name == "aggregate_slots" ||
      name == "aggregate_internal_kernel_handles" ||
      name == "aggregate_external_kernel_admissions") {
    if ($15 + 1 != $16 + 0 || $17 != "0" || $18 != "0")
      reject(label ": one-short prepare evidence is not exact")
  } else if (name == "aggregate_prepare_recovery") {
    if ($15 != $16 || $17 != "0" || $18 != "0")
      reject(label ": full-budget prepare recovery is not exact")
  } else if (name in overload_fixed) {
    if ($15 + 0 != overload_current[name] ||
        $16 + 0 != overload_capacity[name] ||
        (overload_high_water[name] >= 0 &&
         $17 + 0 != overload_high_water[name]) ||
        $18 + 0 != overload_rejections[name])
      reject(label ": overload occupancy/rejection tuple is wrong")
    if (overload_high_water[name] < 0 &&
        ($17 + 0 < $15 + 0 || $17 + 0 > $16 + 0))
      reject(label ": routed inbox high-water is outside its bound")
  }

  if (name ~ /^frame_class_/) {
    class_index = name == "frame_class_256" ? 0 :
                  name == "frame_class_1024" ? 1 :
                  name == "frame_class_4096" ? 2 : 3
    if ($9 + 0 != class_index)
      reject(label ": frame overload class attribution index is wrong")
  } else if ($9 != "0") {
    reject(label ": non-frame overload has a class index")
  }

  overload_value[inv, name, "current"] = $15 + 0
  overload_value[inv, name, "capacity"] = $16 + 0
  ++validated_overload_rows
}

function validate_trace(inv, type, label) {
  label = invocation_label[inv] "/trace/" $6 "/" $7
  if ($9 != $33) reject(label ": trace count/checksum mismatch")
  if (($7 in backing_trace) && $9 != "0")
    reject(label ": project-controlled backing syscall is nonzero")
  trace_value[inv, $7] = $9 + 0
  ++validated_trace_rows
}

function validate_row_shape(record, label, c) {
  label = invocation_label[current_inv] "/" record "/" $6 "/" $7
  for (c = 9; c <= 43; ++c) {
    if (c == 34) continue
    if ($(c) + 0 != 0 && !permitted_nonzero(record, c))
      reject(label ": unexpected nonzero column " c)
  }
}

NR == 1 {
  header_seen = 1
  if (NF != header_count) {
    reject("input header has " NF " columns; expected " header_count)
    next
  }
  for (i = 1; i <= header_count; ++i)
    if ($i != header_field[i])
      reject("input header column " i " is " $i "; expected " \
             header_field[i])
  next
}

{
  ++data_rows
  if (NF != 43) {
    reject("row " NR " has " NF " columns; expected 43")
    next
  }

  if (!canonical_unsigned($1) || !canonical_unsigned($4) ||
      !canonical_unsigned($8) || !canonical_unsigned($9) ||
      !canonical_unsigned($10) || !canonical_unsigned($12) ||
      !canonical_unsigned($13) || !canonical_unsigned($14))
    reject("row " NR ": malformed leading integer field")
  for (i = 15; i <= 29; ++i)
    if (!canonical_unsigned($i))
      reject("row " NR ": malformed integer column " i)
  for (i = 30; i <= 32; ++i)
    if (!canonical_signed($i))
      reject("row " NR ": malformed signed integer column " i)
  for (i = 33; i <= 42; ++i)
    if (!canonical_unsigned($i))
      reject("row " NR ": malformed integer column " i)
  if (!canonical_fixed($11, 3) || !canonical_fixed($43, 6))
    reject("row " NR ": malformed fixed-point field")

  current_inv = invocation_key($1, $2, $3)
  if (!(current_inv in expected_type)) {
    reject("row " NR ": unexpected invocation " $1 "/" $2 "/" $3)
    next
  }
  type = expected_type[current_inv]
  if (!invocation_seen[current_inv]) {
    invocation_seen[current_inv] = 1
    ++observed_invocations
  }
  if (last_inv != "" && current_inv != last_inv) closed_invocation[last_inv] = 1
  if (current_inv != last_inv && (current_inv in closed_invocation))
    reject("invocation re-enters a noncontiguous row block: " \
           invocation_label[current_inv])
  last_inv = current_inv

  if ($4 != "1" || $34 != "1")
    reject("row " NR ": schema/status is not 1")
  if ($8 + 0 != expected_metrics[current_inv])
    reject("row " NR ": metrics_enabled disagrees with the invocation")

  signature = row_signature($5, $6, $7)
  if (!((type SUBSEP signature) in expected_topology))
    reject("row " NR ": unexpected topology row " $5 "/" $6 "/" $7 \
           " for " invocation_label[current_inv])
  ++topology_count[current_inv, signature]
  ++invocation_rows[current_inv]
  validate_row_shape($5)

  if ($5 == "summary") {
    if ($25 != "0" || $26 != "0" || $27 != "0" || $28 != "0" ||
        $29 != "0")
      reject(invocation_label[current_inv] \
             "/summary: allocation/backing delta is nonzero")
    check_rate($9 + 0, $10 + 0, $11 + 0,
               invocation_label[current_inv] "/summary")
    if (type == "snapshot" &&
        ($9 != "100000" || $12 != "0" || $13 != "0" || $14 != "0" ||
         $33 != "27"))
      reject(invocation_label[current_inv] \
             "/summary: snapshot work/checksum tuple is not frozen")
    summary_iterations[current_inv] = $9
    summary_elapsed[current_inv] = $10
    summary_p50[current_inv] = $12
    summary_p95[current_inv] = $13
    summary_p99[current_inv] = $14
    summary_checksum[current_inv] = $33
    ++validated_zero_rows
  } else if ($5 == "release") {
    if ($25 != "0" || $26 != "0" || $27 != "0" || $28 != "0" ||
        $29 != "0")
      reject(invocation_label[current_inv] \
             "/release: wrapper release allocated or touched backing")
    ++validated_zero_rows
  } else if ($5 == "workload") {
    workload_iterations[current_inv, $7] = $9
    workload_current[current_inv, $7] = $15
    workload_rejections[current_inv, $7] = $18
    workload_checksum[current_inv, $7] = $33
    ++validated_workload_rows
  } else if ($5 == "plan") {
    label = invocation_label[current_inv] "/plan/" $7
    if ($15 != $21 || $22 != "0" || $24 != "0" || $43 != "0.000000" ||
        $15 == "0")
      reject(label ": actual/planned requirement is not exact")
    if ($15 != plan_expected[$7])
      reject(label ": requirement differs from the frozen aggregate plan")
    plan_value[current_inv, $7] = $15
    ++validated_plan_rows
  } else if ($5 == "lifecycle") {
    label = invocation_label[current_inv] "/lifecycle/" $7
    if ($7 == "runtime_state") {
      if ($15 != "3" || $16 != "3" || $17 != "9" || $21 != "9" ||
          $33 == "0")
        reject(label ": sealed caller-backed lifecycle tuple is wrong")
    } else if ($15 != "1" || $16 != "1") {
      reject(label ": final observation epoch tuple is wrong")
    }
  } else if ($5 == "resource") {
    validate_resource(current_inv, type)
  } else if ($5 == "validation") {
    label = invocation_label[current_inv] "/validation/" $7
    if ($24 != "0") reject(label ": violations are nonzero")
    expected = $7 == "memory" ? 3 :
               $7 == "resource_capacity" ? 19 :
               $7 == "resource_plan" ? 27 : 9
    if ($15 + 0 != expected)
      reject(label ": check count differs from the complete aggregate")
    if ($7 == "component_bound_kinds" &&
        ($16 != "9" || $17 != "0"))
      reject(label ": exact/conservative component totals are wrong")
  } else if ($5 == "frame_class") {
    validate_frame(current_inv, type)
  } else if ($5 == "event") {
    if ($9 != $33)
      reject(invocation_label[current_inv] "/event/" $7 \
             ": event count/checksum mismatch")
    event_value[current_inv, $7] = $9 + 0
    ++validated_event_rows
  } else if ($5 == "latency_sample") {
    label = invocation_label[current_inv] "/latency_sample"
    if ($10 == "0" || $16 != "4096" || $15 == "0" ||
        $9 + 0 < 1 || $9 + 0 > $15 + 0)
      reject(label ": invalid reservoir sequence/latency/capacity")
    sequence_key = current_inv SUBSEP $9
    if (sequence_key in latency_sequence)
      reject(label ": duplicate reservoir source sequence " $9)
    latency_sequence[sequence_key] = 1
    if (!(current_inv in latency_seen)) latency_seen[current_inv] = $15
    else if (latency_seen[current_inv] != $15)
      reject(label ": inconsistent sample_seen value")
    latency[current_inv, ++latency_count[current_inv]] = $10 + 0
    ++validated_latency_rows
  } else if ($5 == "overload") {
    validate_overload(current_inv)
  } else if ($5 == "trace") {
    validate_trace(current_inv, type)
  }
}

function decimal_trim(value) {
  sub(/^0+/, "", value)
  return value == "" ? "0" : value
}

function decimal_compare(lhs, rhs) {
  lhs = decimal_trim(lhs)
  rhs = decimal_trim(rhs)
  if (length(lhs) != length(rhs)) return length(lhs) < length(rhs) ? -1 : 1
  return lhs == rhs ? 0 : (("x" lhs) < ("x" rhs) ? -1 : 1)
}

function decimal_equal(lhs, rhs) {
  return ("x" decimal_trim(lhs)) == ("x" decimal_trim(rhs))
}

function decimal_add(lhs, rhs,    i, j, carry, sum, digit, result) {
  i = length(lhs)
  j = length(rhs)
  carry = 0
  result = ""
  while (i > 0 || j > 0 || carry != 0) {
    sum = carry
    if (i > 0) sum += substr(lhs, i--, 1) + 0
    if (j > 0) sum += substr(rhs, j--, 1) + 0
    digit = sum % 10
    carry = int(sum / 10)
    result = digit result
  }
  return decimal_trim(result)
}

function decimal_subtract(lhs, rhs,    i, j, borrow, difference, digit,
                          result) {
  i = length(lhs)
  j = length(rhs)
  borrow = 0
  result = ""
  while (i > 0) {
    difference = substr(lhs, i--, 1) - borrow
    if (j > 0) difference -= substr(rhs, j--, 1)
    if (difference < 0) {
      difference += 10
      borrow = 1
    } else {
      borrow = 0
    }
    result = difference result
  }
  return decimal_trim(result)
}

function u64_add(lhs, rhs, result) {
  result = decimal_add(lhs, rhs)
  while (decimal_compare(result, "18446744073709551616") >= 0)
    result = decimal_subtract(result, "18446744073709551616")
  return result
}

function sort_latency(inv, count,    gap, i, j, value) {
  for (gap = int(count / 2); gap != 0; gap = int(gap / 2)) {
    for (i = gap + 1; i <= count; ++i) {
      value = latency[inv, i]
      j = i
      while (j > gap && latency[inv, j - gap] > value) {
        latency[inv, j] = latency[inv, j - gap]
        j -= gap
      }
      latency[inv, j] = value
    }
  }
}

function validate_steady(inv, type,    label, cycles, container_iterations,
                         socket_before, scalar, vector, socket_final,
                         transferred, socket_checksum, expected_checksum,
                         expected_samples, i, name) {
  label = invocation_label[inv]
  cycles = summary_iterations[inv] + 0
  if (cycles <= 0) reject(label ": mixed workload completed no cycles")

  container_iterations = workload_iterations[inv,
      "container_large_data_churn"] + 0
  if (container_iterations != cycles * 4)
    reject(label ": container churn is not four operations per mixed cycle")
  if (!decimal_equal(workload_current[inv, "container_large_data_churn"],
                     workload_checksum[inv,
                         "container_large_data_churn"]))
    reject(label ": container final-state checksum disagrees with its oracle")

  if (workload_iterations[inv, "strand_exactly_once"] + 0 != cycles ||
      workload_current[inv, "strand_exactly_once"] + 0 != cycles ||
      workload_checksum[inv, "strand_exactly_once"] + 0 != cycles)
    reject(label ": strand exactly-once count differs from mixed cycles")

  socket_before = workload_iterations[inv, "socket_transactions"] + 0
  if (socket_before <= 0 || workload_checksum[inv, "socket_transactions"] + \
      0 != socket_before)
    reject(label ": steady socket transaction count/checksum is invalid")
  scalar = workload_iterations[inv, "socket_scalar_transactions"] + 0
  vector = workload_iterations[inv, "socket_vector_transactions"] + 0
  socket_final = scalar + vector
  if (socket_final < socket_before ||
      scalar != int((socket_final + 1) / 2) ||
      vector != int(socket_final / 2))
    reject(label ": scalar/vector socket exactly-once partition is invalid")
  transferred = workload_checksum[inv, "socket_vector_transactions"] + 0
  socket_checksum = workload_checksum[inv,
      "socket_scalar_transactions"] + 0
  if (transferred != scalar + vector * 2 ||
      socket_checksum != socket_final * 163 + transferred)
    reject(label ": socket byte/checksum equation is invalid")

  if (workload_iterations[inv, "timer_expirations"] + 0 <= 0 ||
      workload_iterations[inv, "timer_expirations"] != \
      workload_checksum[inv, "timer_expirations"])
    reject(label ": timer expiration count/checksum is invalid")
  if (workload_iterations[inv, "structured_fanout"] != "192" ||
      workload_checksum[inv, "structured_fanout"] != "1152")
    reject(label ": structured fanout aggregate is not 32/32/128")
  if (workload_iterations[inv, "timer_storm"] != "32" ||
      workload_rejections[inv, "timer_storm"] != "1")
    reject(label ": timer storm is not exact fill plus one rejection")

  expected_checksum = workload_checksum[inv, "container_large_data_churn"]
  expected_checksum = u64_add(expected_checksum,
                              workload_iterations[inv,
                                  "socket_transactions"])
  expected_checksum = u64_add(expected_checksum,
                              workload_iterations[inv, "timer_expirations"])
  expected_checksum = u64_add(expected_checksum, "192")
  if (!decimal_equal(summary_checksum[inv], expected_checksum))
    reject(label ": summary checksum fails the independent workload sum")

  if (event_value[inv, "timer_cancellations"] != 32 ||
      event_value[inv, "timer_shutdown_cancellations"] != 0 ||
      event_value[inv, "timer_clock_failures"] != 0 ||
      event_value[inv, "timer_expirations"] < \
          workload_iterations[inv, "timer_expirations"] + 0 ||
      event_value[inv, "timer_expiry_batches"] <= 0 ||
      event_value[inv, "timer_maximum_expiry_batch"] < 1 ||
      event_value[inv, "timer_maximum_expiry_batch"] > 8 ||
      event_value[inv, "timer_backend_waits"] <= 0 ||
      event_value[inv, "timer_zero_timeout_waits"] <= 0 ||
      event_value[inv, "timer_wake_requests"] <= 0)
    reject(label ": always-on timer activity semantics are invalid")

  if (expected_metrics[inv] == 0) {
    for (i = 1; i <= event_count; ++i) {
      name = event_name[i]
      if ((name in gated_event) && event_value[inv, name] != 0)
        reject(label ": default-off telemetry is nonzero for " name)
    }
  } else {
    if (event_value[inv, "executor_accepted_posts"] <= 0 ||
        event_value[inv, "executor_accepted_posts"] != \
            event_value[inv, "executor_executed_tasks"] ||
        event_value[inv, "executor_targeted_posts"] != 0 ||
        event_value[inv, "executor_inline_dispatches"] != 32 ||
        event_value[inv, "executor_successful_steals"] > \
            event_value[inv, "executor_executed_tasks"] ||
        event_value[inv, "executor_park_announcements"] <= 0 ||
        event_value[inv, "executor_futex_waits"] <= 0 ||
        event_value[inv, "executor_wake_requests"] <= 0 ||
        event_value[inv, "executor_wake_syscalls"] <= 0 ||
        event_value[inv, "executor_post_rejections"] != 0 ||
        event_value[inv, "executor_futex_waits"] > \
            event_value[inv, "executor_park_announcements"] ||
        event_value[inv, "executor_wake_syscalls"] > \
            event_value[inv, "executor_wake_requests"] ||
        event_value[inv, "executor_wake_requests"] != \
            event_value[inv, "executor_wake_syscalls"] + \
            event_value[inv, "executor_wake_misses"])
      reject(label ": enabled executor telemetry equations are invalid")
    if (event_value[inv, "reactor_wake_requests"] <= 0 ||
        event_value[inv, "reactor_wake_syscalls"] <= 0 ||
        event_value[inv, "reactor_wake_drain_syscalls"] <= 0 ||
        event_value[inv, "reactor_backend_wait_syscalls"] <= 0 ||
        event_value[inv, "reactor_wake_syscalls"] > \
            event_value[inv, "reactor_wake_requests"] ||
        event_value[inv, "reactor_data_read_syscalls"] != socket_final ||
        event_value[inv, "reactor_data_write_syscalls"] != socket_final ||
        event_value[inv, "reactor_completion_posts"] != socket_final * 2 ||
        event_value[inv, "reactor_duplicate_syscalls"] != socket_final * 2 ||
        event_value[inv, "reactor_duplicate_close_syscalls"] != \
            socket_final * 2 ||
        event_value[inv, "reactor_registry_change_syscalls"] != \
            socket_final * 4 ||
        event_value[inv, "reactor_registry_add_records"] != \
            socket_final * 2 ||
        event_value[inv, "reactor_registry_modify_records"] != 0 ||
        event_value[inv, "reactor_registry_delete_records"] != \
            socket_final * 2 ||
        event_value[inv, "reactor_validation_syscalls"] != socket_final * 4 ||
        event_value[inv, "reactor_registry_probes"] != socket_final * 4 ||
        event_value[inv, "reactor_registry_change_syscalls"] != \
            event_value[inv, "reactor_registry_add_records"] + \
            event_value[inv, "reactor_registry_modify_records"] + \
            event_value[inv, "reactor_registry_delete_records"] ||
        event_value[inv, "reactor_speculative_attempts"] != 0 ||
        event_value[inv, "reactor_speculative_hits"] != 0 ||
        event_value[inv, "reactor_speculative_misses"] != 0)
      reject(label ": enabled reactor telemetry/workload equations are invalid")
  }

  expected_samples = type == "smoke" && cycles < 4096 ? cycles : 4096
  if (latency_count[inv] != expected_samples)
    reject(label ": latency reservoir row count is not min(cycles, 4096)")
  else {
    if (latency_seen[inv] + 0 != cycles)
      reject(label ": latency sample_seen differs from completed cycles")
    sort_latency(inv, expected_samples)
    p50 = latency[inv, int((expected_samples * 50 + 99) / 100)]
    p95 = latency[inv, int((expected_samples * 95 + 99) / 100)]
    p99 = latency[inv, int((expected_samples * 99 + 99) / 100)]
    if (summary_p50[inv] + 0 != p50 || summary_p95[inv] + 0 != p95 ||
        summary_p99[inv] + 0 != p99)
      reject(label ": p50/p95/p99 do not match the raw latency rows")
    if (summary_p50[inv] + 0 > summary_p95[inv] + 0 ||
        summary_p95[inv] + 0 > summary_p99[inv] + 0)
      reject(label ": reported latency percentiles are unordered")
    ++validated_percentile_triplets
  }

  if (plan_value[inv, "backing_bytes"] != \
          plan_value[inv, "supplied_backing_bytes"] ||
      plan_value[inv, "slot_count"] != plan_value[inv, "admitted_slots"] ||
      plan_value[inv, "internal_kernel_handles"] != \
          plan_value[inv, "admitted_internal_kernel_handles"] ||
      plan_value[inv, "external_kernel_admissions"] != \
          plan_value[inv, "admitted_external_kernel_admissions"])
    reject(label ": compiled, admitted, and supplied plan totals disagree")
  if (plan_value[inv, "committed_bytes"] + 0 > \
          plan_value[inv, "backing_bytes"] + 0 ||
      plan_value[inv, "stack_bytes"] + 0 > \
          plan_value[inv, "backing_bytes"] + 0 ||
      plan_value[inv, "metadata_bytes"] + 0 > \
          plan_value[inv, "backing_bytes"] + 0)
    reject(label ": plan byte categories exceed caller backing")

  for (i = 1; i <= resource_count; ++i) {
    name = resource_name[i]
    if (res_capacity[inv, "steady", name] != \
            res_capacity[inv, "final", name] ||
        res_planned[inv, "steady", name] != \
            res_planned[inv, "final", name] ||
        res_bound_kind[inv, "steady", name] != \
            res_bound_kind[inv, "final", name])
      reject(label ": steady/final plan identity changed for " name)
    if (res_high_water[inv, "final", name] < \
            res_high_water[inv, "steady", name] ||
        res_rejections[inv, "final", name] < \
            res_rejections[inv, "steady", name] ||
        res_failures[inv, "final", name] < \
            res_failures[inv, "steady", name] ||
        res_fallbacks[inv, "final", name] < \
            res_fallbacks[inv, "steady", name])
      reject(label ": final resource counters regressed for " name)
  }
  ++validated_steady_invocations
}

function validate_trace_invocation(inv, type,    label, i, sum) {
  label = invocation_label[inv]
  if (trace_value[inv, "prctl_markers"] != 2)
    reject(label ": trace does not have exactly two boundary markers")
  for (i = 1; i <= backing_trace_count; ++i)
    if (trace_value[inv, backing_trace_name[i]] != 0)
      reject(label ": backing syscall " backing_trace_name[i] " is nonzero")
  sum = trace_value[inv, "prctl_markers"] + trace_value[inv, "futex"] + \
        trace_value[inv, "epoll_wait_family"] + \
        trace_value[inv, "epoll_ctl"]
  if (trace_value[inv, "syscall_entries"] < sum)
    reject(label ": total syscall entries are below attributed calls")
  if (type == "trace-snapshot") {
    if (trace_value[inv, "futex"] != 0 ||
        trace_value[inv, "epoll_wait_family"] != 0 ||
        trace_value[inv, "epoll_ctl"] != 0)
      reject(label ": snapshot reader performed synchronization/backend calls")
  } else if (trace_value[inv, "futex"] <= 0 ||
             trace_value[inv, "epoll_wait_family"] <= 0 ||
             trace_value[inv, "epoll_ctl"] <= 0) {
    reject(label ": active trace failed to observe expected runtime calls")
  }
  ++validated_trace_invocations
}

function validate_plan_pair(off_inv, on_inv, label,    i, name) {
  label = invocation_label[off_inv] " vs " invocation_label[on_inv]
  for (i = 1; i <= plan_count; ++i) {
    name = plan_name[i]
    if (plan_value[off_inv, name] != plan_value[on_inv, name])
      reject(label ": metrics mode changed compiled plan field " name)
  }
  ++validated_plan_pairs
}

END {
  if (!header_seen) reject("input is empty")

  for (i = 1; i <= expected_invocations; ++i) {
    inv = expected_invocation[i]
    type = expected_type[inv]
    if (!(inv in invocation_seen)) {
      reject("missing invocation " invocation_label[inv])
      continue
    }
    dynamic_latency_rows = type == "smoke" ?
        (summary_iterations[inv] + 0 < 4096 ?
             summary_iterations[inv] + 0 : 4096) : 0
    invocation_expected_rows = expected_rows[type] + dynamic_latency_rows
    if (invocation_rows[inv] != invocation_expected_rows)
      reject(invocation_label[inv] ": observed " invocation_rows[inv] \
             " rows; expected " invocation_expected_rows)
    for (j = 1; j <= expected_signature_count[type]; ++j) {
      signature = expected_signature[type, j]
      signature_expected = expected_topology[type, signature]
      if (signature_expected < 0) signature_expected = dynamic_latency_rows
      if (topology_count[inv, signature] != signature_expected)
        reject(invocation_label[inv] ": row topology count is " \
               topology_count[inv, signature] "; expected " \
               signature_expected)
    }

    if (type == "steady" || type == "smoke") {
      validate_steady(inv, type)
      if (type == "smoke") expected_smoke_latency_rows += dynamic_latency_rows
      expected_latency_rows += type == "smoke" ? dynamic_latency_rows : 4096
    }
    else if (type ~ /^trace-/)
      validate_trace_invocation(inv, type)
    else if (type == "overload" &&
             overload_value[inv, "aggregate_prepare_recovery", "capacity"] != \
             overload_value[inv, "aggregate_slots", "capacity"])
      reject(invocation_label[inv] \
             ": prepare recovery did not use the rejected slot plan")
  }

  if (observed_invocations != expected_invocations)
    reject("observed invocation count differs from the exact run matrix")

  validate_plan_pair(invocation_key(0, "metrics-off-warmup", "smoke"),
                     invocation_key(0, "metrics-on-warmup", "smoke"))
  if (smoke_only != 1) {
    for (run = 1; run <= expected_pairs; ++run)
      validate_plan_pair(invocation_key(run, "metrics-off", "steady"),
                         invocation_key(run, "metrics-on", "steady"))
  }

  steady_invocations = smoke_only == 1 ? 0 : 2 * expected_pairs
  smoke_invocations = 2
  runtime_invocations = steady_invocations + smoke_invocations
  snapshot_invocations = smoke_only == 1 ? 0 : 2 * (expected_pairs + 1)
  expected_data_rows = steady_invocations * expected_rows["steady"] + \
      smoke_invocations * expected_rows["smoke"] + \
      expected_smoke_latency_rows + \
      snapshot_invocations * expected_rows["snapshot"] + \
      (smoke_only == 1 ? 0 : expected_rows["overload"] + \
       expected_rows["trace-steady"] + expected_rows["trace-overload"] + \
       expected_rows["trace-snapshot"])
  if (data_rows != expected_data_rows)
    reject("total data-row count differs from the exact invocation topology")

  if (failures) exit 1

  print "schema", "check", "observed", "expected", "status"
  print 1, "data_rows", data_rows, expected_data_rows, "pass"
  print 1, "invocations", observed_invocations, expected_invocations, "pass"
  print 1, "runtime_topologies", validated_steady_invocations,
        runtime_invocations, "pass"
  print 1, "plan_rows", validated_plan_rows, runtime_invocations * 13, "pass"
  print 1, "plan_mode_pairs", validated_plan_pairs,
        smoke_only == 1 ? 1 : expected_pairs + 1, "pass"
  print 1, "resource_rows", validated_resource_rows,
        runtime_invocations * 39 + snapshot_invocations * 19, "pass"
  print 1, "frame_rows", validated_frame_rows,
        (runtime_invocations + snapshot_invocations) * 4, "pass"
  print 1, "workload_rows", validated_workload_rows,
        runtime_invocations * 8, "pass"
  print 1, "event_rows", validated_event_rows,
        runtime_invocations * 38, "pass"
  print 1, "overload_rows", validated_overload_rows + 0,
        smoke_only == 1 ? 0 : 25, "pass"
  print 1, "trace_rows", validated_trace_rows + 0,
        smoke_only == 1 ? 0 : 39, "pass"
  print 1, "trace_invocations", validated_trace_invocations + 0,
        smoke_only == 1 ? 0 : 3, "pass"
  print 1, "latency_rows", validated_latency_rows,
        expected_latency_rows, "pass"
  print 1, "latency_percentile_triplets", validated_percentile_triplets,
        runtime_invocations, "pass"
  print 1, "zero_allocation_backing_rows", validated_zero_rows,
        runtime_invocations * 2 + snapshot_invocations, "pass"
}
