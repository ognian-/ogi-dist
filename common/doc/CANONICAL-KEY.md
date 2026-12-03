# Canonical Boundary Keys

**Header:** `<ogi/canonical_key.hpp>`

Small deterministic helpers for semantic identity derived from a cell rank,
a feature hash, and a tuple of boundary signatures.  The service is intended for
callers that need a stable derivation identity without tying that identity to a
particular storage address.

## API

```cpp
enum class boundary_order_mode { ordered, unordered, oriented };

uint64_t canonical_boundary_hash(uint8_t rank,
                                 uint64_t feature_hash,
                                 uint64_t* boundary_signatures,
                                 size_t count,
                                 boundary_order_mode mode) noexcept;

void sort_boundary_signatures(uint64_t* first, size_t count) noexcept;
```

`unordered` mode sorts the boundary signatures before hashing and preserves
duplicates.  `ordered` mode keeps caller order.  `oriented` mode keeps caller
order and folds position markers, so reversing the same signatures changes the
key even when the feature hash is unchanged.

The signature pointer is a caller borrow and must name `count` writable
`uint64_t` objects (or may be null when `count == 0`). `unordered` mode sorts
that array in place and therefore invalidates its prior order; `ordered` and
`oriented` read without modifying it. No helper retains the pointer after the
call.

## Identity Boundaries

Canonical boundary keys are **semantic derivation identities**.  They are not:

- storage-level numeric IDs;
- transitive support-closure IDs;
- content-index lookups that find objects by exact support.

Always include the feature hash when two cells may share support but differ in
label, state, mutation payload, orientation, or other domain data.

## Legacy Helpers

`canonical_signature_tuple_hash`, `canonical_legacy_boundary_hash`, and
`canonical_legacy_boundary_builder` centralize older byte layouts for migrations
that must preserve public hash values.  New code should prefer
`canonical_boundary_hash` unless compatibility requires the legacy layout.

## Typical Use

Use the legacy helpers only when an existing byte layout must be preserved for
compatibility.  New code should prefer `canonical_boundary_hash` and keep domain
feature hashing separate from boundary tuple hashing.

## Cost and concurrency

The helpers allocate no storage, perform no mapping or syscall, do not block,
schedule, or cancel work, and have no capacity/failure result. Invalid borrowed
memory is a caller precondition rather than a recoverable resource condition.

`ordered` and `oriented` hashing are O(count) time and O(1) additional space.
`unordered` is O(count log count) time and uses the bounded O(log count) call
stack of `ogi::sort`; the hash pass itself remains O(count). Calls over distinct
arrays are independent. Concurrent access to the same signature array is safe
only when all calls are nonmutating; an unordered call requires external
serialization against every other access.
