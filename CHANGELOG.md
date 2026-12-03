# Changelog

This project records user-visible changes here. Entries remain under
`Unreleased` until an exact commit has passed the release policy and has a
signed release record.

## Unreleased

### Added

- A caller-planned runtime surface for bounded executors, coroutine frames,
  structured concurrency, reactor operations, timers, sockets, and aggregate
  resource observability.
- Strict installed-consumer and dependency-evidence gates for the no-hosted
  C++ runtime profile.
- Reproducible release, provenance, install-manifest, checksum, and SBOM
  qualification machinery.

### Changed

- Runtime capacity and resource failure are explicit checked contracts rather
  than implicit growth through convenience APIs.
- The GCC-derived `<meta>` adaptation now carries its SPDX expression,
  upstream notice, pinned provenance, and complete license texts.

No release date is implied by this section.
