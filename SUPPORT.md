# Support and versioning

## Release support boundary

libogi is pre-1.0 software. Within one `0.Y` line, patch releases preserve the
documented source and package contracts except where a correctness or security
repair cannot do so safely. A new minor release may make deliberate breaking
changes. The generated CMake package therefore accepts the same minor series;
it does not promise broad major-version compatibility.

Only a platform/profile row named in a release's immutable sign-off record is
supported by that release. A row without native evidence is unqualified, even
if the source configures there. Emulation and Linux compatibility layers do not
substitute for native evidence.

Each claimed row records the operating-system image, architecture, libc and
sysroot, reflection-capable GCC source commit and artifact digest, binutils,
CMake, exact CTest count, skip count and explanation, package evidence, and
strict dependency evidence. Unsanitized strict Debug/Release evidence and
sanitizer evidence are separate claims.

The intended qualification matrix is:

| Native system | Required profiles before it may be claimed |
|---|---|
| FreeBSD | Debug, Release, and usable native ASan/TSan profiles |
| Linux/glibc | Debug, Release, ASan, TSan, and UBSan |
| Linux/musl | Debug, Release, supported ASan/TSan/UBSan, strict dependency, and installed consumer |

x86-64 and AArch64 are independent claims. A release may support a strict
subset of this intended matrix, but its documentation and sign-off must state
that subset exactly and must not silently skip mandatory tests.

## Runtime and package scope

The supported core is the explicit, caller-planned API documented for the
release. Capacity exhaustion is supported only through the documented checked
or fallible operations; violating a programmer precondition can still be a
fail-fast error. Hosted exception compatibility is opt-in and is not part of
the strict no-C++-runtime claim.

The released SDK is currently header-only. A compiled support library is not a
supported artifact unless a later release policy adds an ABI version, SONAME,
visibility/export list, binary compatibility promise, and dedicated evidence.

## Security and defect reports

Report a suspected vulnerability privately to the repository maintainer
before opening a public issue. Include the affected release/tag, native
platform and profile, a minimal reproducer, and whether the strict or hosted
surface is involved. Ordinary defects should include the same reproducibility
information and the relevant evidence artifact when available.

Support for a release ends when its minor line is superseded unless the release
sign-off explicitly declares a longer window. Repository `HEAD` and unsigned
archives are development snapshots, not supported releases.
