# Coroutine Library

C++20 trait-driven coroutine framework.  A single `task<T, Traits>`
type covers CPU-bound, blocking-I/O-offload, and hybrid workloads by selecting
compile-time trait bundles that control scheduling, cancellation,
context propagation, error handling, frame allocation, and synchronisation.
The strict surface requires no hosted C++ standard library. Exception capture
is retained behind the separate, incompatible `ogi::hosted` policy.

## Architecture

```
CoroTraits ──────────> task<T, Traits>
                          │
              ┌───────────┼───────────┐
              │           │           │
      promise_fields  final_awaiter  frame provider
              │                       (planned domain +
      await_transform                  explicit libc/POSIX adapters)
              │
    ┌─────────┼─────────┐
    │         │         │
  when_all  when_any  spawn_tuple  spawn_tuple_any
    │         │         │            │
  fork_task + done_count (N+1 pattern)

Executor concept ──> executor_ref (type-erased, 16 B)
    │                 executor_handle (owning shared-core handle)
    │                 executor_plan (aggregate regions/stacks/topology)
    │
    ├── work_stealing_executor (3-tier: lock-free deque → inbox → shared queue)
    │     └── lock-free chase_lev_deque, thread_inbox, futex
    ├── strand (serialised execution through base)
    ├── io_thread (blocking-work offload)
    ├── io_reactor (FreeBSD kqueue / Linux epoll readiness + timers)
    └── thread_pool

runtime_plan ──> one caller-backed root + typed component DAG
    ├── task_scope / task_group / parallel_for resources
    └── prepare → start → seal → reverse stop/join

stop_source / stop_token ──> cancel_point, stop_callback

Sync: async_mutex, async_event, channel, async_semaphore,
      async_barrier, async_latch

I/O vocabulary: io_env, io_result, buffer, stream, execution_context
(backends: io_thread blocking offload; FreeBSD/Linux io_reactor descriptors)

parallel_for (chunked data parallelism)
```

## Documentation

| Doc | Topics |
|-----|--------|
| [TRAITS](TRAITS.md) | CoroTraits concept, enums, predefined bundles, DAG validation |
| [TASK](TASK.md) | task<T, Traits>, promise_type, frame allocation, HALO, await_transform |
| [EXECUTOR](EXECUTOR.md) | Executor concept, executor_handle, lifetime-aware executor_ref, shared-core ABI, shutdown contract matrix |
| [EXECUTOR-PLANNING](EXECUTOR-PLANNING.md) | Aggregate borrowed executor roots, owning adapters, stacks, affinity, rollback, shutdown bounds |
| [RUNTIME-PLANNING](RUNTIME-PLANNING.md) | Complete typed runtime root, lifecycle/seal boundary, budgets, snapshots, extension protocol |
| [THREAD-POOL](../THREAD-POOL.md) | thread_pool shared-queue executor, queue capacity defaults, serialized drain stop |
| [WORK-STEALING-EXECUTOR](WORK-STEALING-EXECUTOR.md) | work_stealing_executor, lock-free chase_lev_deque, thread_inbox, futex, v2 worker defaults |
| [STRAND](STRAND.md) | strand, serialised execution, drain coroutine |
| [IO-THREAD](IO-THREAD.md) | io_thread, blocking-work offload, queue capacity defaults, serialized drain stop |
| [IO-REACTOR](IO-REACTOR.md) | io_reactor, async_file_descriptor, backend strategy, post queue defaults |
| [SOCKET-IO](SOCKET-IO.md) | Bounded accept/connect/readv/writev, ownership, partial I/O, capacity |
| [TIMERS](TIMERS.md) | caller-backed timer heap, sleep, timeout/deadline composition, races and shutdown |
| [DESTROY-QUEUES](DESTROY-QUEUES.md) | worker/shared destroy queues and teardown drain contract |
| [COMBINATORS](COMBINATORS.md) | when_all, when_any, spawn_tuple, spawn_tuple_any, heterogeneous awaitables/results, fork_task |
| [STRUCTURED-CONCURRENCY](STRUCTURED-CONCURRENCY.md) | bounded task_scope/task_group, runtime-count fanout, deadlines, runtime components |
| [STOP-TOKEN](STOP-TOKEN.md) | stop_source, stop_token, stop_callback, cancel_point, race_state |
| [SYNC-PRIMITIVES](SYNC-PRIMITIVES.md) | async_mutex, async_event, async_semaphore, async_barrier, async_latch |
| [CHANNEL](CHANNEL.md) | channel<T>, channel_result, MPMC ring buffer, capacity defaults |
| [IO-VOCABULARY](IO-VOCABULARY.md) | io_env, io_result, buffer, stream, IoAwaitable |
| [EXECUTION-CONTEXT](EXECUTION-CONTEXT.md) | Static caller-backed service graph, dependency/capability validation, reverse stop |
| [FRAME-ALLOCATORS](FRAME-ALLOCATORS.md) | Caller-backed frame domains, reservations, providers, oversize policy |
| [PARALLEL-FOR](PARALLEL-FOR.md) | parallel_for, chunked data parallelism, target chunk defaults |

## Headers

Coroutine-specific headers live in `common/include/ogi/coro/`; the shared
`thread_pool` executor lives in `common/include/ogi/thread_pool.hpp`.  All types
are in `namespace ogi`.

| Header | Doc |
|--------|-----|
| `traits.hpp` | TRAITS |
| `task.hpp` | TASK |
| `frame_domain.hpp` | FRAME-ALLOCATORS |
| `executor.hpp` | EXECUTOR |
| `executor_ref.hpp` | EXECUTOR |
| `executor_handle.hpp` | EXECUTOR |
| `executor_plan.hpp` | EXECUTOR-PLANNING |
| `runtime.hpp` | RUNTIME-PLANNING |
| `../thread_pool.hpp` | THREAD-POOL |
| `work_stealing_executor.hpp` | WORK-STEALING-EXECUTOR |
| `strand.hpp` | STRAND |
| `io_thread.hpp` | IO-THREAD |
| `io_reactor.hpp` | IO-REACTOR |
| `timer.hpp` | TIMERS |
| `async_fd.hpp` | IO-REACTOR |
| `socket.hpp` | SOCKET-IO |
| `when_all.hpp` | COMBINATORS |
| `when_any.hpp` | COMBINATORS |
| `spawn_tuple.hpp` | COMBINATORS |
| `any_result.hpp` | COMBINATORS |
| `fanout.hpp` | COMBINATORS |
| `task_scope.hpp` | STRUCTURED-CONCURRENCY |
| `task_group.hpp` | STRUCTURED-CONCURRENCY |
| `stop_token.hpp` | STOP-TOKEN |
| `async_mutex.hpp` | SYNC-PRIMITIVES |
| `async_event.hpp` | SYNC-PRIMITIVES |
| `semaphore.hpp` | SYNC-PRIMITIVES |
| `barrier.hpp` | SYNC-PRIMITIVES |
| `latch.hpp` | SYNC-PRIMITIVES |
| `channel.hpp` | CHANNEL |
| `io_env.hpp` | IO-VOCABULARY |
| `io_result.hpp` | IO-VOCABULARY |
| `buffer.hpp` | IO-VOCABULARY |
| `stream.hpp` | IO-VOCABULARY |
| `execution_context.hpp` | EXECUTION-CONTEXT |
| `parallel_for.hpp` | PARALLEL-FOR |
| `detail/promise_fields.hpp` | TASK |
| `detail/final_awaiter.hpp` | TASK |
| `detail/destroy_queue.hpp` | DESTROY-QUEUES |
| `detail/cancel_point.hpp` | STOP-TOKEN |
| `detail/done_count.hpp` | COMBINATORS |
| `detail/fork_task.hpp` | COMBINATORS |
| `detail/result_pack.hpp` | COMBINATORS |
| `detail/recycling_pool.hpp` | FRAME-ALLOCATORS |
| `detail/frame_page_alloc.hpp` | FRAME-ALLOCATORS |
| `detail/chase_lev_deque.hpp` | WORK-STEALING-EXECUTOR |
| `detail/thread_inbox.hpp` | WORK-STEALING-EXECUTOR |
| `detail/futex.hpp` | WORK-STEALING-EXECUTOR |

## Predefined Trait Bundles

| Bundle | scheduler | prio | cancel | context | error | provider | sync | Use case |
|--------|-----------|------|--------|---------|-------|----------|------|----------|
| `cpu_trait` | work_stealing | 1 | none | tls_only | fail_fast | hosted POSIX 64-byte | minimal | libc/POSIX migration |
| `io_trait` | shared_queue | 1 | stop_token | io_env | io_result | hosted libc | minimal | libc/POSIX migration |
| `hybrid_trait` | work_stealing | 8 | stop_token | both | hosted: exception capture; otherwise: fail fast | hosted libc | rich | libc/POSIX migration |
| `compute_trait` | work_stealing | 16 | none | tls_only | fail_fast | hosted POSIX page | rich | libc/POSIX migration |
| `inline_trait` | inline_only | 1 | none | tls_only | fail_fast | hosted POSIX 64-byte | minimal | libc/POSIX tests |

The corresponding `planned_*_trait` aliases preserve every column except
`provider`, which becomes `planned_frame_provider` backed by the current
runtime domain/reservation.
