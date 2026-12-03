# Cooperative Dyadic Region Allocator experiment

This directory contains the deliberately non-installed CDRA prototype. It is
an evaluation surface, not a replacement allocator or a release claim. The
experiment asks whether explicit dyadic topology is useful for coarse stable
regions and copy-avoiding right growth when callers are willing to plan
placement and capacity in advance.

The implementation has no hosted C++ or third-party dependency. It performs
no allocation, mapping, advice, locking, or I/O. The caller owns and keeps
alive:

- one `2^Bits`-byte arena aligned to `2^LeafShift`;
- a separate `metadata_size`-byte span aligned to `metadata_alignment`;
- when selected, a separate `frontier_size`-byte summary span aligned to
  `frontier_alignment`;
- every live `cdra_region` ownership token; and
- any synchronization required around allocator operations.

`requirements()` is an exact metadata requirement. `arena_size`, `leaf_size`,
`leaf_count`, `node_count`, `metadata_size`, and `metadata_alignment` are exact
`constexpr` geometry values. The arena remains a separate caller resource so
composition cannot silently turn two spans with different lifetimes into one
allocation. `frontier_requirements()` likewise reports the exact optional
summary resource: `height + 1` counters and no allocator-owned storage.

## Representation

The complete binary tree stores two bits per logical node:

- `FREE`: the complete node is available;
- `FULL`: one caller owns the complete node; and
- `SPLIT`: authority belongs to the two children.

The canonical rule is strict: every stored descendant of a `FREE` or `FULL`
node is `FREE`. Two free children coalesce immediately on release. Two full
children do not merge, because they are distinct caller-owned regions with
distinct release tokens. `debug_validate_state()` checks this representation
and `snapshot()` reconstructs the canonical frontier and reports the
experiment counters. Both are deliberate full-tree structural scans.

## Optional frontier summary

`initialize_with_frontier()` attaches a caller-owned count of canonical free
nodes at each order. The legacy `initialize()` path remains summary-free. The
allocator updates attached counts synchronously on split, claim, release,
coalesce, ordinary right promotion, and composite rollback; no address or
placement rule changes.

`try_frontier_snapshot()` reads exactly `height + 1` counters to report free
bytes, free-node count, and the largest free order. Composite planning may use
the same counts to reject impossible capacity, skip an unnecessary containing-
envelope traversal, or omit empty fallback-order passes. It still chooses the
same smallest-envelope/lowest-base plan as the packed tree.

The summary is accounting, not allocator-owned cursor state. The caller must
keep it alive, preserve its bytes, and apply the allocator's external-
serialization rule to it. Full `snapshot()` and `debug_validate_state()`
independently reconstruct and cross-check the counts, so they remain the
corruption-detection surfaces; the fast query is not a replacement for full
validation.

The allocator is externally serialized. Ordinary fixed metadata words are an
intentional first step; there is no atomicity, helping, versioning, or
lock-free claim. Owner identity is also intentionally absent from metadata.
Releasing a fabricated, partial, stale, or other caller's token violates the
ownership contract; detectable invalid tokens return `invalid_release`.

## Operations and policies

`try_acquire({min, preferred, max, placement, growth_order})` returns a naturally
arena-relative aligned power-of-two region within the closed order range. It
tries the preferred order and then smaller accepted orders for the two
unreserved placements. A larger free envelope necessarily contains a
preferred-order node, so an upward fallback cannot recover a preferred-order
miss. Declared placement either returns the preferred current view or fails:
the same ceiling reservation would still be unavailable for a smaller view.
Invalid requests, exhaustion, and corrupt state are distinct errors.

`growth_order` is normally `cdra_no_growth_order`, the aggregate default. The
`reserve_declared_right_growth` placement instead requires an explicit
`preferred_order <= growth_order <= height`. It claims a node at that ceiling
and returns its leftmost current-order descendant. The returned token exposes
`reservation`, `reserved_size`, and `has_growth_reservation`: reserved bytes
are deliberately unavailable to other callers even before they become current
capacity. This is a caller-chosen budget, not free speculative growth.

`try_acquire_in(envelope, request)` constrains the same operation to one
caller-named dyadic subtree. Naming the exact growth envelope turns placement
into a one-node search without adding an allocator-owned cursor or summary.
The envelope is only a coordinate; ownership remains in the returned token.

`try_claim_exact(id)` claims one precise free node. `release(region)` returns
exactly one complete owned node, or the complete declared reservation when the
current view is smaller. `try_expand_right(region&)` promotes an ordinary left
child when its right buddy is free. Inside a declared reservation it advances
the current view without searching or changing topology. Both forms double
current capacity and preserve the data pointer. Failed acquire, exact-claim,
release validation, and expansion paths do not mutate metadata or the caller's
token.

`try_acquire_composite(leaves, directory, capacity)` is the exact-size,
explicitly non-contiguous alternative. The caller supplies a fixed-capacity
directory of compact `cdra_region_id` coordinates; CDRA allocates and retains
nothing. A read-only preflight reports `capacity_exhausted` separately from
`insufficient_directory`, then the allocator claims the complete plan or none
of it. `try_composite_segment_count(leaves)` reports the exact bound for the
current externally serialized topology,
`composite_worst_case_segments(leaves)` provides the topology-independent
bound, and `composite_directory_requirements(count)` describes the exact
caller resource.

`composite_segment(composite, index)` derives each stable pointer and dyadic
capacity. Segments are ordered logical pieces, but no contiguous relationship
between consecutive pieces is promised. `release_composite(composite&)`
validates the whole directory before mutation, rejects forged, duplicate,
overlapping, partial, or stale ownership descriptions, releases all pieces,
and clears both the used entries and token. The common planner selects the
smallest free envelope able to contain the complete request and decomposes its
left prefix; only a topology with no such envelope falls back to a
multi-envelope pack. This keeps the observed fixed bound small without the
large-envelope scattering of `preserve_right_growth`.

`cdra_planned_builder<T, Allocator>` in
`ogi/experimental/cdra_planned_builder.hpp` is the typed, declared-size caller
layer. The caller supplies the allocator and fixed segment directory. Layout
queries expose element bytes, exact leaf-rounded allocation, element capacity,
tail capacity, and the live topology's exact directory count before mutation.
Element geometry must divide a leaf and respect its alignment; zero-element
plans are valid and allocate nothing.

The high-throughput construction surface is deliberately planning-oriented:
`try_construction_chunk()` exposes the next contiguous uninitialized logical
piece, the caller establishes object lifetimes, and
`commit_constructed(count)` records exactly what succeeded. The checked
`try_emplace_back()` path remains available for individual construction.
`try_seal()` rejects an incomplete declared plan.

After sealing, `try_cursor()` validates the complete composite once. Its
`chunk()`/`advance(count)` path crosses each segment once without repeating
the defensive ownership scan per element; `next()` is the element-wise form.
`try_at()` intentionally retains full defensive validation so its cost is
visible. `try_release()` validates before destroying committed objects in
reverse order, then transactionally releases and clears the composite. For a
trivially destructible element type, release publishes the exact final
`destroyed_elements` count once and does not revisit the directory or
individual elements. A non-trivial type retains one counter publication after
each destructor so its existing progress observability is unchanged. Returned
element and segment addresses remain stable until release. Builders and
cursors require the same external serialization and allocator/directory
lifetime discipline as CDRA itself.

A caller that deliberately established no object lifetimes may instead select
`try_abandon_unconstructed()`. It rejects inactive builders and any plan with a
committed object before inspecting the ownership token. For an allocated empty
plan, the allocator's transactional `release_composite()` is the one complete
validation and sole mutation gate; corrupt tokens preserve exact builder and
allocator state for repair and retry. Zero-element plans retain their
allocation-free reset. This explicit operation is never selected implicitly by
`try_release()`, destruction, or move-assignment cleanup.

The two deterministic placements are deliberately narrow:

- `pack_for_coalescing` selects the smallest suitable maximal free envelope,
  then its leftmost requested-order descendant. This packs work near existing
  splits and preserves larger untouched envelopes.
- `preserve_right_growth` selects the largest suitable maximal free envelope,
  then its leftmost requested-order descendant. This leaves the immediate
  right buddy available for promotion where the current topology permits. It
  is retained as the phase-one heuristic baseline and is not the recommended
  revised policy.
- `reserve_declared_right_growth` selects the smallest free envelope able to
  provide the declared reservation, owns that complete corridor, and returns
  its leftmost current-order view. Scratch cannot consume the promise.

Neither policy knows lifetimes, NUMA topology, or owner intent beyond the
request. Callers still have to choose the policy thoughtfully.

## Build the experiment

The allocator has its own source targets. Configure libogi with
`BUILD_TESTING=ON`, then build and run the focused tests.

```sh
cmake --build build --target ogi_common_test_cdra ogi_common_test_cdra_frontier \
  ogi_common_test_cdra_planned_builder ogi_cdra_strict_compile
ctest --test-dir build -R '^common\.test_cdra(_frontier|_planned_builder)?$' \
  --output-on-failure
```

The `ogi_cdra_benchmark` target runs a comparison with direct and controlled
page allocation, the default `chain_allocator`, and `chain<int>`.
