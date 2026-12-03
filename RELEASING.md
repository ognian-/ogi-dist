# Release checklist

The release operator completes every item below. `RELEASE-POLICY.md` defines
the non-negotiable rules; this file gives the operational order.

## 1. Freeze the candidate

- Select the exact commit and version; require a clean worktree and no staged
  changes.
- Resolve the outstanding runtime findings and record the candidate commit
  before running qualification.
- Move user-visible changes from `Unreleased` only after all qualification
  steps pass.

Example preflight commands:

```sh
release_ref=$(git rev-parse HEAD)
git diff --quiet
git diff --cached --quiet
cmake -DSOURCE_ROOT="$PWD" \
  -DIMPORT_HISTORY_ROOT=/absolute/checkout-with-original-import \
  -DREQUIRE_IMPORT_HISTORY=ON \
  -DGIT=/absolute/pinned/bin/git \
  -P cmake/release/CheckThirdPartyProvenance.cmake
cmake -DTOOLCHAIN_ID=linux-musl-x86_64-gcc17-20260530 \
  -DREQUIRE_LOCKED=ON \
  -DVERIFY_OBSERVED=OFF \
  -P cmake/release/CheckToolchainLock.cmake
```

Provision the native matrix, workflow, and toolchain lock for the release
candidate with the immutable compiler bundle, sysroot, and runner image.
Use `REQUIRE_LOCKED=ON` for release qualification.

The provenance checker verifies the current digest, SPDX expression, notice,
license texts, and manifest shapes. `REQUIRE_IMPORT_HISTORY=ON` also verifies
the recorded import Git object. Use `IMPORT_HISTORY_ROOT` to supply the
checkout with the original import. Release qualification requires the import
object and the upstream GCC checkout before creating the archive.

## 2. Qualify native lanes

- Provision every toolchain from the exact locked artifact; do not compile a
  toolchain during the qualification run.
- Use an unsanitized `Release` matrix row with the complete test surface and
  `benchmarks=all` for both archive-reproduction builds. Debug, sanitizer, and
  strict-only rows provide additional evidence but cannot replace this lane.
- Run strict unsanitized Debug and Release separately from ASan, TSan, and
  UBSan.
- Require the declared exact test count and zero unexplained skip for every
  lane. Preserve configure, build, CTest JUnit XML and text inventory/log,
  dependency, package, and
  benchmark evidence.
- Run the platform-specific dependency allowlist. The Linux/musl allowlist is
  not valid evidence for glibc or FreeBSD.
- Recheck the ref, compiler/linker hashes, sysroot, and runner image at the end
  of every native run. Timed benchmark evidence additionally rechecks its
  CPU/NUMA, load, governor, frequency, and boost state.

The canonical lane entry point is `cmake/run-native-lane.sh`. The release
orchestrator must invoke it through an operator-provided network-isolation
wrapper and must archive its fail-noisy evidence.

## 3. Reproduce and inspect the package

- Produce one `git archive` from the candidate and extract it twice.
- Run two network-disabled configure/build/test/install cycles from that
  archive with the locked toolchain and deterministic environment.
- Install into the canonical `sdk/` layout. Run
  `CheckInstallTree.cmake` on both trees and `CompareInstallTrees.cmake`
  across them.
- Make both source and build roots unavailable, then configure/build/run all
  exported-component consumers copied outside those roots with package
  registries and network fetching disabled.
- Create the SDK archives twice and require identical SHA-256 digests.

The install integration must install the project and third-party license texts
and `THIRD_PARTY_NOTICES.md` at the paths listed in the expected manifest.

`cmake/release/qualify-release.sh` implements this sequence. It requires an
externally enforced network-isolation mechanism, its seven-row attestation,
and an immutable runner identity. It also proves that a pinned HTTPS object is
reachable immediately before and after a probe while the same probe starts but
cannot complete through the wrapper. This functional check supplements, but
does not replace, the runner/platform attestation because a point probe cannot
prove every network path is denied.

The attestation is a tab-separated file with exactly these keys, in any order:

```text
schema_version<TAB>1
network_policy<TAB><the --network-policy value>
executor_sha256<TAB><SHA-256 of --offline-exec>
runner_image_digest<TAB><the locked runner digest>
denial_scope<TAB>all-process-egress-denied
attestation_state<TAB>enforced
attester_identity<TAB><nonempty external issuer identity>
```

Set the locked executable and substrate observations, then run the qualifier:

```sh
export OGI_RELEASE_CXX=/absolute/pinned/bin/g++
export OGI_RELEASE_CC=/absolute/pinned/bin/gcc
export OGI_RELEASE_LD=/absolute/pinned/bin/ld
export OGI_RELEASE_AR=/absolute/pinned/bin/ar
export OGI_RELEASE_RANLIB=/absolute/pinned/bin/ranlib
export OGI_RELEASE_NM=/absolute/pinned/bin/nm
export OGI_RELEASE_READELF=/absolute/pinned/bin/readelf
export OGI_RELEASE_STRIP=/absolute/pinned/bin/strip
export OGI_RELEASE_GIT=/absolute/pinned/bin/git
export OGI_RELEASE_ARCHIVE_TOOL=/absolute/pinned/bin/tar
export OGI_RELEASE_CMAKE=/absolute/pinned/bin/cmake
export OGI_TOOLCHAIN_ROOT=/absolute/provisioned/compiler-root
export OGI_COMPILER_BUNDLE_SHA256=<64-hex-digest>
export OGI_GCC_ARTIFACT_PATH=/absolute/pinned/gcc-bundle.tar
export OGI_SYSROOT_SHA256=<64-hex-digest>
export OGI_SYSROOT_ARTIFACT_PATH=/absolute/pinned/sysroot-bundle.tar
export OGI_SYSROOT_ID=<locked-sysroot-identity>
export OGI_SYSROOT_ROOT=/absolute/provisioned/sysroot
export OGI_RUNNER_IMAGE_DIGEST=sha256:<64-hex-digest>
export OGI_GCC_SOURCE_ROOT=/absolute/verified/gcc-source
export OGI_GCC_SOURCE_COMMIT=<40-hex-commit>
export OGI_IMPORT_HISTORY_ROOT=/absolute/checkout-with-original-import

cmake/release/qualify-release.sh \
  --ref "$release_ref" --version 0.1.0 \
  --lane linux-musl-rel \
  --toolchain-id linux-musl-x86_64-gcc17-20260530 \
  --expected-tests <frozen-lane-count> --expected-consumers 10 \
  --offline-exec /absolute/pinned/network-isolation-wrapper \
  --network-policy <immutable-policy-id> \
  --network-attestation /absolute/runner/network-attestation.tsv \
  --network-probe-url https://raw.githubusercontent.com/gcc-mirror/gcc/54ddb5ff8b91bf518e69ed9221ed4530e7ad55af/COPYING.RUNTIME \
  --network-probe-sha256 9d6b43ce4d8de0c878bf16b54d8e7a10d9bd42b75178153e3af6a815bdc90f74 \
  --output /absolute/empty/release-output
```

`--version` must exactly equal the root `project(... VERSION ...)`, and the
selected matrix row must be an unsanitized `Release`, non-strict-only,
`benchmarks=all`, `inventory-locked` row with the declared test count and
toolchain. The resulting exact run becomes qualifying evidence only when its
toolchain row is also `locked`; no matrix row is pre-promoted circularly.
The command requires the reviewed lock row before either build.

## 4. Generate release metadata

The orchestrator generates metadata after all other gates. For a manual
reproduction, set `SOURCE_DATE_EPOCH` to the candidate commit time and pass
every final, co-located artifact to the generator:

```sh
export SOURCE_DATE_EPOCH=$(git show -s --format=%ct "$release_ref")
cmake -DOUTPUT_DIR=/absolute/release/output \
  -DPROJECT_VERSION=0.1.0 \
  -DPROJECT_REF="$release_ref" \
  -DGIT=/absolute/pinned/bin/git \
  -DTOOLCHAIN_IDS=linux-musl-x86_64-gcc17-20260530 \
  -DARTIFACTS=/absolute/release/output/libogi-0.1.0.tar\;/absolute/release/output/libogi-sdk-0.1.0.tar\;/absolute/release/output/libogi-evidence-0.1.0.tar\;/absolute/release/output/libogi-qualification-0.1.0.tsv \
  -P cmake/release/GenerateReleaseMetadata.cmake
```

Validate `SHA256SUMS`, inspect the SPDX 2.3 JSON, and copy the complete native
evidence set beside them. The checksum file covers the SBOM and archives, but
never itself.

## 5. Sign and record

- Copy `cmake/release/release-signoff-template.tsv`; add exactly one complete
  row with every artifact/evidence/toolchain hash, provenance reviewer,
  native claim, test/skip count, and approval identity.
- Create an annotated signed tag at the exact tested commit.
- Create detached signatures for the archives, SBOM, checksums, evidence
  bundle, and completed sign-off record.
- Append tag object, signer fingerprint, signature hashes, and timestamp to the
  sign-off row without rebuilding the already tested archives.
- Verify all signatures and hashes from a fresh checkout before publication.

An unavailable runner, missing immutable digest, nonidentical build, changed
ref, unexplained skip, provenance ambiguity, or manual artifact edit stops the
release. Record it as blocked; do not weaken the policy to obtain a green row.
