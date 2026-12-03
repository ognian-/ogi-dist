# Planned timers and deadlines

`io_reactor` includes a fixed-capacity monotonic timer service. Timers share the
reactor thread and its existing user/eventfd wake handle: there is no timer
thread, per-timer kernel handle, per-timer allocation, or polling loop.

## Plan and storage formula

```cpp
struct timer_service_options {
  size_t capacity = 1024;
  size_t expiry_batch_size = 64;
  uint64_t resolution_nanoseconds = 1'000'000; // one millisecond
};

auto required = timer_service_requirements(options);
```

`capacity` is simultaneous live admission, including an awaitable reserved by
the caller but not yet suspended. `expiry_batch_size` is the maximum number of
cancelled/expired continuations delivered in one reactor pass and must be in
`[1, capacity]`. Resolution must be between one millisecond and one second.
The cross-platform minimum is deliberate: Linux `epoll_wait` exposes
millisecond timeouts, so FreeBSD uses the same rounding contract.

The exact caller backing is:

- `capacity` generation-protected operation-pool records and operation slots;
- `capacity * sizeof(timer_operation*)` min-heap entries; and
- `expiry_batch_size * sizeof(timer_operation*)` completion-batch entries,

plus checked alignment padding. `timer_service_requirements` and
`io_reactor::requirements` perform every multiply, addition, and alignment
check. `io_reactor_resource_plan` publishes the three counts and reports zero
dedicated timer wake handles because the existing reactor wake is shared.

The heap gives O(log N) admission/cancellation and O(log N) removal per expiry.
At most `expiry_batch_size` completions are delivered per pass. Thus the
documented worst-case expiry work per pass is
`O(expiry_batch_size * log(capacity))`; a remaining due timer forces a
zero-timeout pass rather than exceeding the selected batch.

## Time vocabulary and awaiters

```cpp
struct monotonic_deadline { uint64_t nanoseconds; };
struct timer_duration { uint64_t nanoseconds; };

auto now = try_monotonic_now();
auto later = try_monotonic_deadline_after(duration);
auto a = reactor.sleep_until(deadline);
auto b = reactor.sleep_for(duration);
auto c = sleep_until(reactor, deadline); // generic forwarding form

timer_result result = co_await reactor.sleep_for(duration);
```

Absolute values use `CLOCK_MONOTONIC`, represented as unsigned nanoseconds so
the range is independent of host `time_t`. `timer_duration` provides checked
millisecond and microsecond factories. A zero duration or past deadline is an
immediate successful expiry and consumes no slot. Future deadlines round up to
the configured resolution and therefore never fire early. Rounding or
addition overflow returns `invalid_deadline` with
`resource_errc::arithmetic_overflow`. A clock syscall/representation failure
returns `clock_failure` with its errno and fails all currently installed timers
once; the service remains available for a later successful clock read.

`CLOCK_MONOTONIC` is unaffected by wall-clock steps. Its platform-defined
suspend behavior is retained: a platform whose monotonic clock pauses during
suspend also pauses these deadlines. A backward observation delays expiry
rather than completing early; the next absolute comparison remains decisive.

Admission failure is carried by the awaitable result. A one-over call is ready
immediately with `capacity_exhausted` and installs no heap entry. The operation
pool snapshot records capacity, current use, high water, rejection, and
failure counts. Unawaited reserved awaitables release their slot. Destroying a
coroutine while its timer is pending is a lifetime violation and traps,
matching the ordinary live-task rule.

## Cancellation, completion, and shutdown

Timer awaiters consume the effective `io_env` stop token. Setup, expiry,
cancellation, and shutdown share one locked state transition; only the first
pending-to-ready transition wins. The loser does not resume or release the slot
a second time. A completion targeting the reactor resumes on the reactor
thread. An `io_env.compute_executor` or distinct `io_env.executor` is posted to
that selected executor and inherits its accepting/lifetime precondition.

`io_reactor::stop()` closes new timer admission, changes every installed timer
to `service_stopped`, and drains those completions before its reactor thread
exits. An awaitable reserved but not yet suspended observes `service_stopped`
without suspension. Code whose timer continuation targets the reactor must
consume/destroy its completed task before the reactor's public destroy lane is
closed; alternatively use a still-live external continuation owner. No pending
timer is detached.

From reactor preparation through normal expiry, cancellation, overload, and
stop, timer code performs no allocating `new`, `malloc`, mapping, heap growth,
or backing advice. Slot acquisition from already supplied backing is the only
admission action. Teardown destroys in-place records and returns slots.

## Deadline composition

```cpp
auto result = co_await with_deadline(
    reactor, absolute_deadline, make_operation());
auto result = co_await with_timeout(
    reactor, timer_duration{50'000'000}, make_operation());

co_await request_stop_at<Traits>(reactor, deadline, source);
```

`with_deadline` and `with_timeout` require a stop-token trait and a non-inline
scheduler. They race two explicitly scheduled structured children: a wrapper
around the operation and a timer. The first completion requests sibling
cancellation, and the parent resumes only after both wrappers finish. A value
means the operation won; `unexpected(timer_result)` means expiry, cancellation,
shutdown, clock, or capacity won. Non-cooperative operations remain
non-cooperative: the combinator never detaches them or claims a bounded join.

`deadline_fanout_frame_count() == 5` counts the combinator root, two wrappers,
and two fixed fanout forks. The caller's operation frame is separate. Planned
callers reserve those frames before invoking their lazy factories.
`request_stop_at` is the lower-level deadline-cancellation primitive; it
requests the supplied source only after actual expiry.

## Metrics

`timer_metrics()` reports expirations, user cancellations, shutdown
cancellations, clock-failure batches, delivered batches, maximum batch,
backend waits, zero-timeout waits, and wake requests. The counters are
allocation-free snapshots rather than a globally atomic transaction. An idle
reactor with no timer performs no timer clock read and stays in its single
blocking kqueue/epoll wait.
