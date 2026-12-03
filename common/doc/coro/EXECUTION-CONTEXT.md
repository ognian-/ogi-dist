# Static Service Graph

`ogi::execution_context<Services...>` is a fixed, caller-backed service pack.
The service list is part of the type, so storage, construction order,
dependencies, stop order, and required capabilities are known before any
service lifetime begins. `static_service_pack<Services...>` is an equivalent
name.

The context is composition infrastructure for runtime services. It does not
itself provide blocking I/O or descriptor readiness; those roles belong to
`io_thread` and `io_reactor`.

## Declaring the graph

Services appear in construction order. A dependency must occur exactly once
and before its consumer:

```cpp
struct clock_service {
  void stop() noexcept;
};

struct timer_service {
  clock_service* clock;
  void stop() noexcept;
};

template <>
struct ogi::service_traits<timer_service> {
  using dependencies = ogi::service_dependencies<clock_service>;
  static constexpr ogi::uint32_t required_capabilities =
      static_cast<ogi::uint32_t>(
          ogi::resource_capability::committed_memory);

  template <class Pack>
  static timer_service* construct(void* slot, Pack& pack) noexcept {
    return ::new (slot) timer_service{&pack.template get<clock_service>()};
  }

  static void stop(timer_service& service) noexcept { service.stop(); }
};

using services = ogi::execution_context<clock_service, timer_service>;
static_assert(
    ogi::service_graph_validation<clock_service, timer_service>::valid);
```

The default `service_traits<T>` has no dependencies, requires no extra
capability bits, placement-default-constructs `T`, and calls `T::stop()` when
that expression exists. Construction and stop must be `noexcept`. Specialize
the trait when a service needs dependencies or custom construction. The `Pack`
argument is a restricted view: `get<T>()` compiles only for a type listed in
that service's `dependencies` declaration.

`service_graph_validation<...>` exposes separate `unique`,
`dependencies_present`, `topologically_ordered`, and `valid` verdicts for
plan tooling. Instantiating an invalid `execution_context` is a compile-time
error. The explicit template order is the topological order; the implementation
does not silently reorder services.

## Planning and construction

```cpp
auto required = services::requirements();
auto region = ogi::borrowed_region<services::storage_tag>::try_make(
    memory, required->backing_bytes, required->alignment, provenance);
auto prepared = services::try_prepare(*region, capabilities);
services context{*prepared};
```

`requirements()` returns the aligned aggregate size for every service object.
`try_prepare()` validates the complete region and both generic and
service-specific capability requirements before construction. It returns a
resource error without starting any service lifetime when validation fails.
The context constructor is the no-fail commit stage and placement-constructs
services in template order.

The caller owns the region. It must remain live and unchanged until the context
has stopped and been destroyed. The `execution_context` facade itself contains
only a fixed pointer table and lifecycle counters; there are no registry nodes,
global allocations, RTTI lookups, or hidden mappings.

## Lookup, stop, and destruction

```cpp
auto& timers = context.get<timer_service>();
context.stop();
```

`get<T>()` is a constant-index lookup selected at compile time. Asking for a
type outside the graph is a compile-time error. A trait may use `get<T>()`
during construction only for a declared predecessor.

`stop()` is idempotent and calls service trait stop hooks in reverse graph
order, so consumers stop before their dependencies. Destruction also runs in
reverse order and calls `stop()` first when needed.

The pack provides no internal mutex. Planning, construction, stop, and
destruction require external serialization. A service defines the concurrency
contract of operations reached through its reference.

## Cost and failure contract

- Planning is `O(service_count)` checked arithmetic and region validation.
- Construction, stop, and destruction are each `O(service_count)` with no
  allocation.
- Lookup is constant time and performs no type-erased search.
- Duplicate, missing, cyclic, or incorrectly ordered dependencies are rejected
  at compile time.
- Region, alignment, arithmetic, and capability failures are values returned
  before mutation.
- Service construction is deliberately a no-fail commit operation; expected
  resource or OS failure belongs in preparation, not a throwing constructor.
