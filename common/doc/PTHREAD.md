# Pthread capability contract

`ogi/pthread/thread.hpp` is configured from compile probes, not from the
assumption that every Linux libc exposes glibc extensions. The generated
`ogi/config.hpp` records the exact target triple, Linux libc family, and each
optional pthread capability used by the wrapper.

## Stack APIs

- `thread_attr::set_stack(addr, size)` is the preferred planned-stack API. It
  wraps `pthread_attr_setstack` only when that function compiled in the target
  lane.
- `thread_attr::set_stack_addr(addr)` preserves the obsolete address-only API
  only where `pthread_attr_setstackaddr` is actually declared. On musl it is
  normally unavailable; `expected_policy` returns `ENOTSUP` without changing
  the attribute or creating a thread.
- `set_stack_size` and `set_guard_size` are probed independently.

The corresponding `supports_*()` observers are constant expressions. A caller
that requires a capability may reject its plan before allocating stacks or
starting workers.

## Affinity and naming

Attribute affinity, live-thread set/get affinity, and naming are separate
capabilities. In particular, musl can support live-thread affinity while not
declaring `pthread_attr_setaffinity_np`. Optional calls made with
`capi::expected_policy` return `ENOTSUP` when their configure probe failed.

`thread::set_name` selects either the two-argument `pthread_setname_np` form or
FreeBSD's `pthread_set_name_np` form. No name function is referenced merely
because an OS macro is present.

## Mandatory build requirements

Native lane owners can turn optional capabilities into configure-time
requirements:

```text
OGI_REQUIRE_PTHREAD_ATTR_STACK_ADDRESS
OGI_REQUIRE_PTHREAD_ATTR_AFFINITY
OGI_REQUIRE_PTHREAD_THREAD_AFFINITY
OGI_REQUIRE_PTHREAD_NAMING
```

If a required probe is false, configuration fails with the specific missing
facility. Linux presets also set `OGI_EXPECT_LIBC` to `musl` or `glibc`, so a
runner cannot silently qualify the wrong libc.

## Native lane entry points

`cmake/run-native-lane.sh <preset>` performs a fresh configure, builds all
normal targets and every manual benchmark target, then runs the complete CTest
suite. Supported lane presets are:

- `freebsd-{deb,rel,asan,tsan}`;
- `linux-musl-{deb,rel,asan,tsan,ubsan}`; and
- `linux-glibc-{deb,rel,asan,tsan,ubsan}`.

The GCC trunk install convention is encoded in the existing toolchain files.
A lane is evidence only when the results ledger records a native invocation;
the presence of a preset is not a passing result.
