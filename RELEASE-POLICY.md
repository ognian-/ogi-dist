# Release policy

This policy is normative for a libogi release. A green development build is
not a release qualification.

## Release identity and artifacts

A release is one clean Git commit, one annotated signed tag, one source
archive produced from that commit, and one header-only SDK archive produced
from that source archive. The release also contains `SHA256SUMS`, an SPDX 2.3
SBOM, the native-lane evidence bundle, the qualification record, and a
completed immutable sign-off row.
Artifact names, contents, and hashes are fixed before the tag is signed.

Checksums never include `SHA256SUMS` itself. The SBOM describes the project,
the GCC-derived `<meta>` material, and each released archive; `SHA256SUMS`
then covers the SBOM and every archive. Detached signature hashes belong in
the sign-off record, avoiding a self-referential archive or checksum.

## Reproducibility and isolation

The source archive is extracted into two fresh directories. After the pinned
toolchain is provisioned, both configure/build/test/install runs execute with
network access disabled. They use the same relative layout and logical `sdk/`
install prefix but deliberately distinct physical extraction roots, so an
absolute-path leak cannot hide behind reuse of one directory. They share
`SOURCE_DATE_EPOCH`, locale, timezone, umask, generator, flags, and lane
definition. The resulting SDK trees and archives must be byte-identical. SDK
archive ownership, timestamps, and ordinary file/directory modes are
canonicalized by the recorded archive command; this is the only predeclared
metadata normalization. Any other difference is a failure, and a post-hoc
waiver is not allowed.

Consumers are copied outside both extracted trees. The source and build trees
are made unavailable before those consumers configure, build, and run against
the installed package. Package registries and network fetching remain disabled.

Network isolation is both functionally tested and externally attested. A
pinned HTTPS object must be reachable with matching content immediately before
and after the same probe is denied by the wrapper. The immutable wrapper hash,
policy identity, probe transcript, and runner-issued all-process-egress-denied
attestation are bundled as evidence. The point probe is not treated as proof of
complete isolation by itself.

## Native evidence

Every claimed lane uses a `locked` row in `cmake/release/toolchain-lock.tsv`.
A locked row contains immutable compiler bundle, compiler, linker/binutils,
sysroot/libc, runner image, source commit, target triple, configure flags, and
CMake identities. `candidate`, `unavailable`, `MISSING`, or an observed hash
mismatch is a hard release failure.

The evidence for each lane records exact configured and executed test sets,
counts, zero unexplained skips, source/ref/toolchain hashes before and after
the run, and strict/package artifacts. Sanitizer runtime dependencies are
reported only as sanitizer evidence and cannot satisfy an unsanitized strict
dependency gate.

The two archive-reproduction runs use an inventory-locked, unsanitized
`Release` row with `strict=OFF`, the complete frozen test count, and
`benchmarks=all`. With a `locked` toolchain, that exact run produces the
qualification evidence; the matrix is not circularly pre-promoted. Debug,
sanitizer, and strict-only profiles cannot substitute for this release-package
lane.

## Package contents and dependency boundary

`cmake/release/expected-install-manifest.txt` is the complete allowlist. The
package scanner rejects missing or extra files, tests, benchmarks, build/source
paths, RPATH/RUNPATH, and binary libraries. The current package has no support
DSO, so SONAME and export checks are explicitly not applicable; discovering a
compiled object, archive, executable, or DSO fails qualification instead of
silently changing that conclusion.

Both installed trees and a fresh extraction of the final SDK archive are
scanned. The evidence bundle retains each scan report, the byte comparison,
package manifests, RPATH/dependency inventories, and unstripped strict
artifacts.

Strict installed consumers must pass the dependency checks on unstripped and
final artifacts. The approved C/POSIX/kernel and statically resolved compiler
helper allowlists are platform-specific and may only shrink without an
explicit reviewed policy change. Linux/musl results do not qualify glibc or
FreeBSD allowlists.

## Licensing and provenance

Every shipped file is covered by the project license or an explicit SPDX and
provenance row. `cppmagic/include/meta` retains the FSF notice and is licensed
under `GPL-3.0-or-later WITH GCC-exception-3.1`; both complete texts ship with
the SDK. The release reviewer verifies the recorded GCC source tree, source
blob, import history, current local hash, and Eligible Compilation Process
requirements. Newly absorbed or copied third-party material blocks release
until the manifest, notice, license bundle, and SBOM are updated.

## Approval

All terminal runtime-frontier rows, benchmark gates, documentation checks, and
native claims must point to immutable evidence. The final reviewer records no
open critical/major correctness finding, no unexplained skip, and no unsigned
or unhashed artifact. Only then may the tag and detached artifact signatures
be created and their identities appended to the release sign-off record.
