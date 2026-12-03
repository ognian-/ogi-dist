#!/bin/sh
set -eu

usage() {
  printf '%s\n' \
    "usage: $0 --ref <git-ref> --version <x.y.z> --lane <preset>" \
    "          --toolchain-id <id> --expected-tests <count>" \
    "          --expected-consumers <count> --offline-exec <absolute-path>" \
    "          --network-policy <immutable-id>" \
    "          --network-attestation <absolute-file>" \
    "          --network-probe-url <https-url>" \
    "          --network-probe-sha256 <64-hex-digest>" \
    "          --output <absolute-directory>" >&2
  exit 64
}

release_ref=
release_version=
native_lane=
toolchain_id=
expected_tests=
expected_consumers=
offline_exec=
network_policy=
network_attestation=
network_probe_url=
network_probe_sha256=
release_output=

while test "$#" -gt 0; do
  case "$1" in
    --ref) test "$#" -ge 2 || usage; release_ref=$2; shift 2 ;;
    --version) test "$#" -ge 2 || usage; release_version=$2; shift 2 ;;
    --lane) test "$#" -ge 2 || usage; native_lane=$2; shift 2 ;;
    --toolchain-id) test "$#" -ge 2 || usage; toolchain_id=$2; shift 2 ;;
    --expected-tests) test "$#" -ge 2 || usage; expected_tests=$2; shift 2 ;;
    --expected-consumers)
      test "$#" -ge 2 || usage
      expected_consumers=$2
      shift 2
      ;;
    --offline-exec) test "$#" -ge 2 || usage; offline_exec=$2; shift 2 ;;
    --network-policy)
      test "$#" -ge 2 || usage
      network_policy=$2
      shift 2
      ;;
    --network-attestation)
      test "$#" -ge 2 || usage
      network_attestation=$2
      shift 2
      ;;
    --network-probe-url)
      test "$#" -ge 2 || usage
      network_probe_url=$2
      shift 2
      ;;
    --network-probe-sha256)
      test "$#" -ge 2 || usage
      network_probe_sha256=$2
      shift 2
      ;;
    --output) test "$#" -ge 2 || usage; release_output=$2; shift 2 ;;
    *) usage ;;
  esac
done

test -n "$release_ref" || usage
test -n "$release_version" || usage
test -n "$native_lane" || usage
test -n "$toolchain_id" || usage
test -n "$expected_tests" || usage
test -n "$expected_consumers" || usage
test -n "$offline_exec" || usage
test -n "$network_policy" || usage
test -n "$network_attestation" || usage
test -n "$network_probe_url" || usage
test -n "$network_probe_sha256" || usage
test -n "$release_output" || usage

case "$release_version" in
  *[!0-9A-Za-z.-]*|'') usage ;;
esac
case "$expected_tests:$expected_consumers" in
  *[!0-9:]*|0:*|*:0|'') usage ;;
esac
case "$network_policy" in
  *[!0-9A-Za-z._:@+-]*|'') usage ;;
esac
case "$offline_exec:$network_attestation:$release_output" in
  /*:/*:/*) ;;
  *)
    printf '%s\n' \
      "offline executor, network attestation, and output must be absolute paths" >&2
    exit 64
    ;;
esac
test -x "$offline_exec" || {
  printf '%s\n' "offline executor is not executable: $offline_exec" >&2
  exit 66
}
test -f "$network_attestation" || {
  printf '%s\n' "network attestation is unavailable: $network_attestation" >&2
  exit 66
}
case "$network_probe_url" in
  https://*) ;;
  *) printf '%s\n' "network probe URL must use https" >&2; exit 64 ;;
esac
if test "$(printf '%s' "$network_probe_url" | wc -l)" -ne 0 ||
   ! printf '%s\n' "$network_probe_url" |
    grep -Eq '^https://[0-9A-Za-z._~:/?#@!$&()*+,=%-]+$'; then
  printf '%s\n' "network probe URL contains unsupported characters" >&2
  exit 64
fi
case "$network_probe_sha256" in
  *[!0-9a-f]*|'')
    printf '%s\n' "network probe SHA-256 must be lowercase hexadecimal" >&2
    exit 64
    ;;
esac
test "${#network_probe_sha256}" -eq 64 || {
  printf '%s\n' "network probe SHA-256 must contain 64 hexadecimal digits" >&2
  exit 64
}

: "${OGI_RELEASE_CXX:?set OGI_RELEASE_CXX to the locked C++ compiler}"
: "${OGI_RELEASE_CC:?set OGI_RELEASE_CC to the locked C compiler}"
: "${OGI_RELEASE_LD:?set OGI_RELEASE_LD to the locked linker}"
: "${OGI_RELEASE_AR:?set OGI_RELEASE_AR to the locked archiver}"
: "${OGI_RELEASE_RANLIB:?set OGI_RELEASE_RANLIB to the locked ranlib}"
: "${OGI_RELEASE_NM:?set OGI_RELEASE_NM to the locked nm}"
: "${OGI_RELEASE_READELF:?set OGI_RELEASE_READELF to the locked readelf}"
: "${OGI_RELEASE_STRIP:?set OGI_RELEASE_STRIP to the locked strip}"
: "${OGI_RELEASE_GIT:?set OGI_RELEASE_GIT to the locked git}"
: "${OGI_RELEASE_ARCHIVE_TOOL:?set OGI_RELEASE_ARCHIVE_TOOL to locked GNU tar}"
: "${OGI_RELEASE_CMAKE:?set OGI_RELEASE_CMAKE to the locked CMake}"
: "${OGI_TOOLCHAIN_ROOT:?set the provisioned immutable compiler root}"
: "${OGI_COMPILER_BUNDLE_SHA256:?set the observed compiler bundle SHA-256}"
: "${OGI_GCC_ARTIFACT_PATH:?set the immutable GCC bundle path}"
: "${OGI_SYSROOT_SHA256:?set the observed sysroot SHA-256}"
: "${OGI_SYSROOT_ARTIFACT_PATH:?set the immutable sysroot bundle path}"
: "${OGI_SYSROOT_ID:?set the locked sysroot identity}"
: "${OGI_SYSROOT_ROOT:?set the provisioned immutable sysroot root}"
: "${OGI_RUNNER_IMAGE_DIGEST:?set the immutable runner image digest}"
: "${OGI_GCC_SOURCE_ROOT:?set OGI_GCC_SOURCE_ROOT to the verified GCC source}"
: "${OGI_GCC_SOURCE_COMMIT:?set the verified GCC source commit}"

for required_file in \
  "$OGI_RELEASE_CXX" "$OGI_RELEASE_CC" "$OGI_RELEASE_LD" \
  "$OGI_RELEASE_AR" "$OGI_RELEASE_RANLIB" "$OGI_RELEASE_NM" \
  "$OGI_RELEASE_READELF" "$OGI_RELEASE_STRIP" "$OGI_RELEASE_GIT" \
  "$OGI_RELEASE_ARCHIVE_TOOL" "$OGI_RELEASE_CMAKE"; do
  case "$required_file" in
    /*) ;;
    *)
      printf '%s\n' "locked executable path must be absolute: $required_file" >&2
      exit 64
      ;;
  esac
  test -x "$required_file" || {
    printf '%s\n' "locked executable is unavailable: $required_file" >&2
    exit 66
  }
done
case "$OGI_TOOLCHAIN_ROOT:$OGI_GCC_ARTIFACT_PATH:$OGI_SYSROOT_ARTIFACT_PATH:$OGI_GCC_SOURCE_ROOT" in
  /*:/*:/*:/*) ;;
  *)
    printf '%s\n' \
      "toolchain, artifact, sysroot-artifact, and GCC-source paths must be absolute" >&2
    exit 64
    ;;
esac
test -d "$OGI_TOOLCHAIN_ROOT" || {
  printf '%s\n' "toolchain root is unavailable: $OGI_TOOLCHAIN_ROOT" >&2
  exit 66
}
test -f "$OGI_GCC_ARTIFACT_PATH" || {
  printf '%s\n' "GCC bundle is unavailable: $OGI_GCC_ARTIFACT_PATH" >&2
  exit 66
}
test -f "$OGI_SYSROOT_ARTIFACT_PATH" || {
  printf '%s\n' "sysroot bundle is unavailable: $OGI_SYSROOT_ARTIFACT_PATH" >&2
  exit 66
}
case "$OGI_SYSROOT_ROOT" in
  /*) ;;
  *) printf '%s\n' "OGI_SYSROOT_ROOT must be absolute" >&2; exit 64 ;;
esac
test -d "$OGI_SYSROOT_ROOT" || {
  printf '%s\n' "sysroot root is unavailable: $OGI_SYSROOT_ROOT" >&2
  exit 66
}
test "$OGI_SYSROOT_ROOT" != / || {
  printf '%s\n' "OGI_SYSROOT_ROOT must be a dedicated root, not /" >&2
  exit 64
}
test -d "$OGI_GCC_SOURCE_ROOT/.git" || {
  printf '%s\n' "GCC source root is not a Git checkout: $OGI_GCC_SOURCE_ROOT" >&2
  exit 66
}

script_dir=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd -P)
repository_root=$(CDPATH= cd -P -- "$script_dir/../.." && pwd -P)
if test -e "$release_output"; then
  test -d "$release_output" && test ! -L "$release_output" || {
    printf '%s\n' \
      "release output must be a real directory, not a file or symlink" >&2
    exit 73
  }
  release_output=$(CDPATH= cd -P -- "$release_output" && pwd -P)
else
  test ! -L "$release_output" || {
    printf '%s\n' "release output must not be a dangling symlink" >&2
    exit 73
  }
  release_output_parent=$(dirname -- "$release_output")
  release_output_name=$(basename -- "$release_output")
  case "$release_output_name" in
    ''|.|..) printf '%s\n' "invalid release output basename" >&2; exit 64 ;;
  esac
  test -d "$release_output_parent" || {
    printf '%s\n' \
      "release output parent must already exist: $release_output_parent" >&2
    exit 73
  }
  release_output_parent=$(
    CDPATH= cd -P -- "$release_output_parent" && pwd -P
  )
  release_output="$release_output_parent/$release_output_name"
fi
case "$release_output/" in
  "$repository_root/"*)
    printf '%s\n' "release output must be outside the source tree" >&2
    exit 64
    ;;
esac

if test -e "$release_output"; then
  test -d "$release_output" || {
    printf '%s\n' "release output exists and is not a directory" >&2
    exit 73
  }
  first_output_entry=$(find "$release_output" -mindepth 1 -maxdepth 1 -print -quit)
  test -z "$first_output_entry" || {
    printf '%s\n' "release output must be empty: $release_output" >&2
    exit 73
  }
else
  "$OGI_RELEASE_CMAKE" -E make_directory "$release_output"
fi

work_parent=${TMPDIR:-/tmp}
qualification_work=$(mktemp -d "$work_parent/libogi-release.XXXXXXXX")
qualification_succeeded=false
cleanup() {
  if test "$qualification_succeeded" = true; then
    case "$qualification_work" in
      "$work_parent"/libogi-release.*)
        "$OGI_RELEASE_CMAKE" -E remove_directory "$qualification_work"
        ;;
      *)
        printf '%s\n' "refusing to clean unexpected path: $qualification_work" >&2
        ;;
    esac
  else
    printf '%s\n' "qualification workspace retained: $qualification_work" >&2
  fi
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

fail() {
  printf '%s\n' "release qualification failed: $*" >&2
  exit 1
}

hash_file() {
  hash_output=$("$OGI_RELEASE_CMAKE" -E sha256sum "$1") || return 1
  printf '%s\n' "${hash_output%% *}"
}

observed_gcc_artifact_sha256=$(hash_file "$OGI_GCC_ARTIFACT_PATH")
test "$observed_gcc_artifact_sha256" = "$OGI_COMPILER_BUNDLE_SHA256" ||
  fail "GCC bundle does not match OGI_COMPILER_BUNDLE_SHA256"
observed_sysroot_sha256=$(hash_file "$OGI_SYSROOT_ARTIFACT_PATH")
test "$observed_sysroot_sha256" = "$OGI_SYSROOT_SHA256" ||
  fail "sysroot bundle does not match OGI_SYSROOT_SHA256"
observed_gcc_source_commit=$(
  "$OGI_RELEASE_GIT" -C "$OGI_GCC_SOURCE_ROOT" rev-parse HEAD
)
test "$observed_gcc_source_commit" = "$OGI_GCC_SOURCE_COMMIT" ||
  fail "GCC source checkout does not match OGI_GCC_SOURCE_COMMIT"
test -z "$("$OGI_RELEASE_GIT" -C "$OGI_GCC_SOURCE_ROOT" status --porcelain=v1 --untracked-files=all)" ||
  fail "GCC source checkout is not clean"
OGI_CXX_SHA256=$(hash_file "$OGI_RELEASE_CXX")
OGI_CMAKE_VERSION=$("$OGI_RELEASE_CMAKE" --version |
  sed -n '1s/^cmake version //p')
export OGI_CXX_SHA256 OGI_CMAKE_VERSION

run_offline() {
  "$offline_exec" "$@"
}

assert_test_log() {
  test_log=$1
  test_label=$2
  summaries=$(sed -n \
    's/^100% tests passed, 0 tests failed out of \([0-9][0-9]*\)$/\1/p' \
    "$test_log")
  test "$summaries" = "$expected_tests" ||
    fail "$test_label CTest summary/count mismatch: expected $expected_tests, got '$summaries'"
  if grep -E '(\*\*\*(Skipped|Not Run)|No tests were found)' "$test_log" >/dev/null; then
    fail "$test_label contains a skipped/not-run test"
  fi
}

result_value() {
  awk -F '\t' -v wanted="$2" '$1 == wanted { print $2 }' "$1"
}

assert_result_value() {
  result_file=$1
  result_label=$2
  result_key=$3
  expected_value=$4
  observed_value=$(result_value "$result_file" "$result_key")
  test "$observed_value" = "$expected_value" ||
    fail "$result_label $result_key is '$observed_value', expected '$expected_value'"
}

assert_native_result() {
  native_result=$1
  native_label=$2
  test -f "$native_result" || fail "$native_label lacks result.tsv"
  for count_key in expected_tests listed_tests executed_tests; do
    observed_count=$(result_value "$native_result" "$count_key")
    test "$observed_count" = "$expected_tests" ||
      fail "$native_label $count_key is '$observed_count', expected $expected_tests"
  done
  for zero_key in failures disabled skipped; do
    observed_count=$(result_value "$native_result" "$zero_key")
    test "$observed_count" = 0 ||
      fail "$native_label $zero_key is '$observed_count', expected 0"
  done
  assert_result_value "$native_result" "$native_label" preset "$native_lane"
  assert_result_value "$native_result" "$native_label" build_type Release
  assert_result_value "$native_result" "$native_label" sanitizer none
  assert_result_value "$native_result" "$native_label" strict OFF
  assert_result_value "$native_result" "$native_label" evidence_status \
    inventory-locked
  assert_result_value "$native_result" "$native_label" toolchain_id "$toolchain_id"
  assert_result_value "$native_result" "$native_label" toolchain_lock_status locked
  assert_result_value "$native_result" "$native_label" source_mode source-archive
  assert_result_value "$native_result" "$native_label" benchmark_targets \
    "$expected_benchmark_targets"
  assert_result_value "$native_result" "$native_label" status pass
}

umask 022
export LC_ALL=C
export TZ=UTC

worktree_state=$("$OGI_RELEASE_GIT" -C "$repository_root" status --porcelain=v1)
test -z "$worktree_state" || fail "source worktree is not clean"
release_commit=$("$OGI_RELEASE_GIT" -C "$repository_root" rev-parse "${release_ref}^{commit}")
head_commit=$("$OGI_RELEASE_GIT" -C "$repository_root" rev-parse HEAD)
test "$release_commit" = "$head_commit" || fail "release ref is not checked-out HEAD"
release_tree=$("$OGI_RELEASE_GIT" -C "$repository_root" rev-parse "${release_commit}^{tree}")
SOURCE_DATE_EPOCH=$("$OGI_RELEASE_GIT" -C "$repository_root" show -s --format=%ct "$release_commit")
export SOURCE_DATE_EPOCH

declared_project_version=$(sed -n \
  's/^[[:space:]]*project[[:space:]]*(libogi[[:space:]]*VERSION[[:space:]]*\([0-9][0-9A-Za-z.-]*\).*$/\1/p' \
  "$repository_root/CMakeLists.txt")
test "$declared_project_version" = "$release_version" ||
  fail "--version '$release_version' != project VERSION '$declared_project_version'"

native_matrix="$repository_root/cmake/native-matrix.tsv"
native_row_count=$(awk -F '\t' -v wanted="$native_lane" \
  'NR > 1 && $1 == wanted { count++ } END { print count + 0 }' "$native_matrix")
test "$native_row_count" -eq 1 ||
  fail "release lane must have exactly one native-matrix row"
native_row=$(awk -F '\t' -v wanted="$native_lane" \
  'NR > 1 && $1 == wanted { print }' "$native_matrix")
tab=$(printf '\t')
saved_ifs=$IFS
IFS=$tab
set -- $native_row
IFS=$saved_ifs
test "$#" -eq 11 || fail "cannot decode release native-matrix row"
matrix_build_type=$4
matrix_sanitizer=$5
matrix_strict=$6
matrix_expected_tests=$7
matrix_evidence_status=$8
matrix_benchmark_mode=$9
matrix_toolchain_id=${11}
test "$matrix_build_type" = Release ||
  fail "archive reproduction requires a Release native lane"
test "$matrix_sanitizer" = none ||
  fail "archive reproduction requires an unsanitized native lane"
test "$matrix_strict" = OFF ||
  fail "archive reproduction requires the complete non-strict-only test surface"
test "$matrix_evidence_status" = inventory-locked ||
  fail "archive reproduction requires an inventory-locked native lane"
test "$matrix_benchmark_mode" = all ||
  fail "archive reproduction requires all benchmark targets"
test "$matrix_expected_tests" = "$expected_tests" ||
  fail "--expected-tests does not equal the frozen native-matrix count"
test "$matrix_toolchain_id" = "$toolchain_id" ||
  fail "--toolchain-id does not equal the native-matrix toolchain"
expected_benchmark_targets=$(awk \
  'NF && $1 !~ /^#/ { count++ } END { print count + 0 }' \
  "$repository_root/cmake/native-benchmark-targets.txt")
test "$expected_benchmark_targets" -gt 0 ||
  fail "release benchmark manifest is empty"
release_consumer_names="
ogi_installed_common
ogi_installed_coroutine
ogi_installed_core
ogi_installed_cppmagic
ogi_installed_executor
ogi_installed_hosted_compat
ogi_installed_planned_runtime
ogi_installed_reactor
ogi_installed_strict_new_surface
ogi_installed_threading
"
frozen_consumer_count=0
for consumer_name in $release_consumer_names; do
  frozen_consumer_count=$((frozen_consumer_count + 1))
done
test "$expected_consumers" -eq "$frozen_consumer_count" ||
  fail "--expected-consumers must equal the frozen exact consumer set ($frozen_consumer_count)"

evidence_dir="$release_output/evidence"
"$OGI_RELEASE_CMAKE" -E make_directory "$evidence_dir"

"$OGI_RELEASE_CMAKE" \
  -DSOURCE_ROOT="$repository_root" \
  -DIMPORT_HISTORY_ROOT="${OGI_IMPORT_HISTORY_ROOT:-$repository_root}" \
  -DGCC_SOURCE_ROOT="$OGI_GCC_SOURCE_ROOT" \
  -DGIT="$OGI_RELEASE_GIT" \
  -DREQUIRE_IMPORT_HISTORY=ON \
  -DREQUIRE_UPSTREAM=ON \
  -P "$script_dir/CheckThirdPartyProvenance.cmake" \
  >"$evidence_dir/provenance.log" 2>&1 || fail "provenance gate"

check_toolchain() {
  "$OGI_RELEASE_CMAKE" \
    -DSOURCE_ROOT="$repository_root" \
    -DTOOLCHAIN_ID="$toolchain_id" \
    -DREQUIRE_LOCKED=ON \
    -DVERIFY_OBSERVED=ON \
    -DCXX="$OGI_RELEASE_CXX" \
    -DCC="$OGI_RELEASE_CC" \
    -DLD="$OGI_RELEASE_LD" \
    -DAR="$OGI_RELEASE_AR" \
    -DRANLIB="$OGI_RELEASE_RANLIB" \
    -DNM="$OGI_RELEASE_NM" \
    -DREADELF="$OGI_RELEASE_READELF" \
    -DSTRIP="$OGI_RELEASE_STRIP" \
    -DGIT="$OGI_RELEASE_GIT" \
    -DARCHIVE_TOOL="$OGI_RELEASE_ARCHIVE_TOOL" \
    -DGCC_SOURCE_ROOT="$OGI_GCC_SOURCE_ROOT" \
    -DOBSERVED_GCC_SOURCE_COMMIT="$OGI_GCC_SOURCE_COMMIT" \
    -DOBSERVED_SYSROOT_IDENTITY="$OGI_SYSROOT_ID" \
    -DOBSERVED_COMPILER_BUNDLE_SHA256="$OGI_COMPILER_BUNDLE_SHA256" \
    -DOBSERVED_SYSROOT_SHA256="$OGI_SYSROOT_SHA256" \
    -DOBSERVED_RUNNER_IMAGE_DIGEST="$OGI_RUNNER_IMAGE_DIGEST" \
    -P "$script_dir/CheckToolchainLock.cmake"
}
check_toolchain >"$evidence_dir/toolchain-before.log" 2>&1 ||
  fail "toolchain lock precheck"

offline_exec_sha256=$(hash_file "$offline_exec")
network_attestation_sha256=$(hash_file "$network_attestation")
if ! awk -F '\t' '
  NF != 2 || $1 == "" || $2 == "" || seen[$1]++ { bad = 1 }
  $1 != "schema_version" && $1 != "network_policy" &&
      $1 != "executor_sha256" && $1 != "runner_image_digest" &&
  $1 != "denial_scope" && $1 != "attestation_state" &&
      $1 != "attester_identity" { bad = 1 }
  $1 == "attester_identity" && $2 !~ /[^[:space:]]/ { bad = 1 }
  END {
    if (NR != 7 || !seen["schema_version"] || !seen["network_policy"] ||
        !seen["executor_sha256"] || !seen["runner_image_digest"] ||
        !seen["denial_scope"] || !seen["attestation_state"] ||
        !seen["attester_identity"]) bad = 1
    exit bad
  }
' "$network_attestation"; then
  fail "network attestation does not match the required seven-row schema"
fi
for attestation_pair in \
    "schema_version:1" \
    "network_policy:$network_policy" \
    "executor_sha256:$offline_exec_sha256" \
    "runner_image_digest:$OGI_RUNNER_IMAGE_DIGEST" \
    "denial_scope:all-process-egress-denied" \
    "attestation_state:enforced"; do
  attestation_key=${attestation_pair%%:*}
  attestation_expected=${attestation_pair#*:}
  attestation_observed=$(result_value "$network_attestation" "$attestation_key")
  test "$attestation_observed" = "$attestation_expected" ||
    fail "network attestation $attestation_key does not match the run"
done
"$OGI_RELEASE_CMAKE" -E copy "$network_attestation" \
  "$evidence_dir/network-isolation-attestation.tsv"

run_network_control() {
  control_label=$1
  control_base="$qualification_work/network-$control_label"
  "$OGI_RELEASE_CMAKE" \
    -DPROBE_URL="$network_probe_url" \
    -DEXPECTED_SHA256="$network_probe_sha256" \
    -DPROBE_OUTPUT="$control_base.payload" \
    -DSTARTED_FILE="$control_base.started" \
    -DSTATUS_FILE="$control_base.status.tsv" \
    -DCOMPLETED_FILE="$control_base.completed" \
    -P "$script_dir/ProbeNetwork.cmake" \
    >"$evidence_dir/network-$control_label.log" 2>&1 ||
    fail "$control_label network reachability control"
  test -f "$control_base.started" && test -f "$control_base.status.tsv" &&
      test -f "$control_base.completed" ||
    fail "$control_label network control lacks execution sentinels"
  test "$(result_value "$control_base.status.tsv" download_code)" = 0 ||
    fail "$control_label network control did not report a successful download"
  test "$(hash_file "$control_base.payload")" = "$network_probe_sha256" ||
    fail "$control_label network control payload changed"
  "$OGI_RELEASE_CMAKE" -E copy "$control_base.status.tsv" \
    "$evidence_dir/network-$control_label-status.tsv"
}

run_network_control control-before
denial_base="$qualification_work/network-denial"
set +e
run_offline "$OGI_RELEASE_CMAKE" \
  -DPROBE_URL="$network_probe_url" \
  -DEXPECTED_SHA256="$network_probe_sha256" \
  -DPROBE_OUTPUT="$denial_base.payload" \
  -DSTARTED_FILE="$denial_base.started" \
  -DSTATUS_FILE="$denial_base.status.tsv" \
  -DCOMPLETED_FILE="$denial_base.completed" \
  -P "$script_dir/ProbeNetwork.cmake" \
  >"$evidence_dir/network-denial.log" 2>&1
denial_status=$?
set -e
test -f "$denial_base.started" ||
  fail "offline executor did not start the network denial probe"
test -f "$denial_base.status.tsv" ||
  fail "offline network probe did not complete a download attempt"
test "$denial_status" -ne 0 ||
  fail "offline executor allowed the pinned HTTPS probe"
denial_download_code=$(result_value "$denial_base.status.tsv" download_code)
case "$denial_download_code" in
  ''|0|*[!0-9]*)
    fail "offline network probe lacks a nonzero download failure code"
    ;;
esac
test ! -e "$denial_base.completed" ||
  fail "offline network probe reported successful completion"
"$OGI_RELEASE_CMAKE" -E copy "$denial_base.status.tsv" \
  "$evidence_dir/network-denial-status.tsv"
run_network_control control-after

{
  printf 'schema_version\t1\n'
  printf 'executor_sha256\t%s\n' "$offline_exec_sha256"
  printf 'network_policy\t%s\n' "$network_policy"
  printf 'attestation_sha256\t%s\n' "$network_attestation_sha256"
  printf 'runner_image_digest\t%s\n' "$OGI_RUNNER_IMAGE_DIGEST"
  printf 'probe_url\t%s\n' "$network_probe_url"
  printf 'probe_sha256\t%s\n' "$network_probe_sha256"
  printf 'control_before\treachable-and-content-matched\n'
  printf 'offline_probe\tstarted-and-network-failed\n'
  printf 'control_after\treachable-and-content-matched\n'
  printf 'external_attestation\trequired-and-bundled\n'
  printf 'contract\tall configure-build-test-install-consume commands use executor\n'
} >"$evidence_dir/network-isolation.tsv"

source_archive="$release_output/libogi-${release_version}.tar"
source_archive_second="$qualification_work/libogi-${release_version}-second.tar"
archive_prefix="libogi-${release_version}/"
"$OGI_RELEASE_GIT" -C "$repository_root" archive --format=tar \
  --prefix="$archive_prefix" -o "$source_archive" "$release_commit"
"$OGI_RELEASE_GIT" -C "$repository_root" archive --format=tar \
  --prefix="$archive_prefix" -o "$source_archive_second" "$release_commit"
source_sha256=$(hash_file "$source_archive")
test "$source_sha256" = "$(hash_file "$source_archive_second")" ||
  fail "two source archives differ"

extract_a="$qualification_work/extract-a"
extract_b="$qualification_work/extract-b"
"$OGI_RELEASE_CMAKE" -E make_directory "$extract_a" "$extract_b"
(cd "$extract_a" && "$OGI_RELEASE_ARCHIVE_TOOL" -xf "$source_archive")
(cd "$extract_b" && "$OGI_RELEASE_ARCHIVE_TOOL" -xf "$source_archive")
source_a="$extract_a/libogi-${release_version}"
source_b="$extract_b/libogi-${release_version}"
test -f "$source_a/CMakeLists.txt" || fail "first source extraction"
test -f "$source_b/CMakeLists.txt" || fail "second source extraction"

run_one_build() {
  build_label=$1
  source_tree=$2
  build_log="$evidence_dir/${build_label}-native-lane.log"
  native_results="$evidence_dir/$build_label/native"
  if ! run_offline env \
      OGI_NATIVE_RESULTS_DIR="$native_results" \
      OGI_RELEASE_CMAKE="$OGI_RELEASE_CMAKE" \
      OGI_RELEASE_GIT="$OGI_RELEASE_GIT" \
      OGI_RELEASE_ARCHIVE_TOOL="$OGI_RELEASE_ARCHIVE_TOOL" \
      OGI_RELEASE_CXX="$OGI_RELEASE_CXX" \
      OGI_TOOLCHAIN_ROOT="$OGI_TOOLCHAIN_ROOT" \
      OGI_GCC_ARTIFACT_PATH="$OGI_GCC_ARTIFACT_PATH" \
      OGI_GCC_SOURCE_ROOT="$OGI_GCC_SOURCE_ROOT" \
      OGI_GCC_SOURCE_COMMIT="$OGI_GCC_SOURCE_COMMIT" \
      OGI_SYSROOT_ARTIFACT_PATH="$OGI_SYSROOT_ARTIFACT_PATH" \
      OGI_SYSROOT_ROOT="$OGI_SYSROOT_ROOT" \
      OGI_SYSROOT_ID="$OGI_SYSROOT_ID" \
      OGI_RUNNER_IMAGE_DIGEST="$OGI_RUNNER_IMAGE_DIGEST" \
      OGI_SOURCE_ARCHIVE_PATH="$source_archive" \
      OGI_SOURCE_ARCHIVE_SHA256="$source_sha256" \
      OGI_EXPECTED_GIT_HEAD="$release_commit" \
      OGI_EXPECTED_GIT_TREE="$release_tree" \
      SOURCE_DATE_EPOCH="$SOURCE_DATE_EPOCH" \
      sh -c \
      'cd "$1" && exec "$2" "$3"' sh \
      "$source_tree" "$source_tree/cmake/run-native-lane.sh" "$native_lane" \
      >"$build_log" 2>&1; then
    tail -100 "$build_log" >&2 || true
    fail "$build_label native lane"
  fi
  assert_test_log "$build_log" "$build_label"
  assert_native_result "$native_results/result.tsv" "$build_label"
}

run_one_build build-a "$source_a"
run_one_build build-b "$source_b"

install_a="$qualification_work/install-a"
install_b="$qualification_work/install-b"
run_offline "$OGI_RELEASE_CMAKE" --install "$source_a/build/$native_lane" \
  --prefix "$install_a/sdk" >"$evidence_dir/install-a.log" 2>&1 ||
  fail "first install"
run_offline "$OGI_RELEASE_CMAKE" --install "$source_b/build/$native_lane" \
  --prefix "$install_b/sdk" >"$evidence_dir/install-b.log" 2>&1 ||
  fail "second install"

forbidden_prefixes="$repository_root;$source_a;$source_b;$qualification_work"
"$OGI_RELEASE_CMAKE" -DROOT="$install_a" \
  -DFORBIDDEN_PREFIXES="$forbidden_prefixes" \
  -DREPORT_FILE="$evidence_dir/install-a.tsv" \
  -P "$script_dir/CheckInstallTree.cmake" || fail "first install-tree scan"
"$OGI_RELEASE_CMAKE" -DROOT="$install_b" \
  -DFORBIDDEN_PREFIXES="$forbidden_prefixes" \
  -DREPORT_FILE="$evidence_dir/install-b.tsv" \
  -P "$script_dir/CheckInstallTree.cmake" || fail "second install-tree scan"
"$OGI_RELEASE_CMAKE" -DROOT_A="$install_a" -DROOT_B="$install_b" \
  -DFORBIDDEN_PREFIXES="$forbidden_prefixes" \
  -DREPORT_FILE="$evidence_dir/install-comparison.tsv" \
  -P "$script_dir/CompareInstallTrees.cmake" || fail "install comparison"

for build_label in build-a build-b; do
  if test "$build_label" = build-a; then
    build_source=$source_a
  else
    build_source=$source_b
  fi
  dependency_output="$build_source/build/$native_lane/cmake/dependency"
  test -d "$dependency_output/evidence" ||
    fail "$build_label lacks strict dependency evidence"
  test -d "$dependency_output/relocated-package-probe/strict-installed-evidence" ||
    fail "$build_label lacks strict installed evidence"
  "$OGI_RELEASE_CMAKE" -E copy_directory "$dependency_output/evidence" \
    "$evidence_dir/$build_label/dependency"
  "$OGI_RELEASE_CMAKE" -E copy_directory \
    "$dependency_output/relocated-package-probe/strict-installed-evidence" \
    "$evidence_dir/$build_label/strict-installed"
  "$OGI_RELEASE_CMAKE" -E copy \
    "$dependency_output/relocated-package-probe/summary.json" \
    "$dependency_output/relocated-package-probe/install-manifest.txt" \
    "$dependency_output/relocated-package-probe/packaged-binaries.tsv" \
    "$evidence_dir/$build_label"
done

consumer_fixture="$qualification_work/consumer-fixture"
"$OGI_RELEASE_CMAKE" -E copy_directory "$source_a/cmake/dependency" \
  "$consumer_fixture"
"$OGI_RELEASE_CMAKE" -E remove_directory "$extract_a"
"$OGI_RELEASE_CMAKE" -E remove_directory "$extract_b"
test ! -e "$source_a" || fail "first source/build tree remains available"
test ! -e "$source_b" || fail "second source/build tree remains available"

detached_full="$qualification_work/detached-full"
run_offline "$OGI_RELEASE_CMAKE" \
  -S "$consumer_fixture/installed" -B "$detached_full" \
  -G "Unix Makefiles" \
  -DCMAKE_CXX_COMPILER="$OGI_RELEASE_CXX" \
  -DCMAKE_BUILD_TYPE=Release \
  -DOgi_ROOT="$install_a/sdk" \
  -DOGI_INSTALLED_EXAMPLE="$install_a/sdk/share/doc/libogi/examples/planned_runtime.cpp" \
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=FALSE \
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=FALSE \
  >"$evidence_dir/detached-full-configure.log" 2>&1 ||
  fail "detached all-component configure"
run_offline "$OGI_RELEASE_CMAKE" --build "$detached_full" --parallel 2 \
  >"$evidence_dir/detached-full-build.log" 2>&1 ||
  fail "detached all-component build"

consumer_count=0
for consumer_name in $release_consumer_names; do
  consumer="$detached_full/$consumer_name"
  test -f "$consumer" && test -x "$consumer" ||
    fail "missing detached consumer $consumer_name"
  run_offline "$consumer" >>"$evidence_dir/detached-consumers.log" 2>&1 ||
    fail "detached consumer $consumer_name"
  consumer_count=$((consumer_count + 1))
done
test "$consumer_count" -eq "$expected_consumers" ||
  fail "expected $expected_consumers detached consumers, ran $consumer_count"
for discovered_consumer in "$detached_full"/ogi_installed_*; do
  test -f "$discovered_consumer" && test -x "$discovered_consumer" || continue
  discovered_name=$(basename "$discovered_consumer")
  case "$discovered_name" in
    ogi_installed_common|ogi_installed_coroutine|ogi_installed_core|\
      ogi_installed_cppmagic|ogi_installed_executor|\
      ogi_installed_hosted_compat|ogi_installed_planned_runtime|\
      ogi_installed_reactor|ogi_installed_strict_new_surface|\
      ogi_installed_threading) ;;
    *) fail "unexpected detached consumer $discovered_name" ;;
  esac
done

detached_core="$qualification_work/detached-core"
run_offline "$OGI_RELEASE_CMAKE" \
  -S "$consumer_fixture/installed" -B "$detached_core" \
  -G "Unix Makefiles" \
  -DCMAKE_CXX_COMPILER="$OGI_RELEASE_CXX" \
  -DCMAKE_BUILD_TYPE=Release \
  -DOgi_ROOT="$install_a/sdk" \
  -DOGI_CORE_ONLY=ON \
  -DCMAKE_DISABLE_FIND_PACKAGE_Threads=TRUE \
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=FALSE \
  -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=FALSE \
  >"$evidence_dir/detached-core-configure.log" 2>&1 ||
  fail "detached core-only configure"
run_offline "$OGI_RELEASE_CMAKE" --build "$detached_core" --parallel 2 \
  >"$evidence_dir/detached-core-build.log" 2>&1 ||
  fail "detached core-only build"
run_offline "$detached_core/ogi_installed_core" \
  >"$evidence_dir/detached-core-run.log" 2>&1 ||
  fail "detached core-only run"

sdk_archive="$release_output/libogi-sdk-${release_version}.tar"
sdk_archive_second="$qualification_work/libogi-sdk-${release_version}-second.tar"
create_sdk_archive() {
  install_root=$1
  archive_path=$2
  (cd "$install_root" && "$OGI_RELEASE_ARCHIVE_TOOL" \
    --sort=name --format=ustar --mtime="@$SOURCE_DATE_EPOCH" \
    --owner=0 --group=0 --numeric-owner --mode='u+rw,go+r-w,a+X' \
    -cf "$archive_path" sdk)
}
create_sdk_archive "$install_a" "$sdk_archive"
create_sdk_archive "$install_b" "$sdk_archive_second"
sdk_sha256=$(hash_file "$sdk_archive")
test "$sdk_sha256" = "$(hash_file "$sdk_archive_second")" ||
  fail "two SDK archives differ"

archive_probe="$qualification_work/sdk-archive-probe"
"$OGI_RELEASE_CMAKE" -E make_directory "$archive_probe"
(cd "$archive_probe" && "$OGI_RELEASE_ARCHIVE_TOOL" -xf "$sdk_archive")
"$OGI_RELEASE_CMAKE" -DROOT="$archive_probe" \
  -DFORBIDDEN_PREFIXES="$forbidden_prefixes" \
  -DREPORT_FILE="$evidence_dir/final-sdk-archive.tsv" \
  -P "$script_dir/CheckInstallTree.cmake" || fail "final SDK archive scan"
"$OGI_RELEASE_CMAKE" -DROOT_A="$install_a" -DROOT_B="$archive_probe" \
  -DFORBIDDEN_PREFIXES="$forbidden_prefixes" \
  -DREPORT_FILE="$evidence_dir/final-sdk-comparison.tsv" \
  -P "$script_dir/CompareInstallTrees.cmake" ||
  fail "final SDK archive content comparison"

end_commit=$("$OGI_RELEASE_GIT" -C "$repository_root" rev-parse HEAD)
end_worktree_state=$("$OGI_RELEASE_GIT" -C "$repository_root" status --porcelain=v1)
test "$end_commit" = "$release_commit" || fail "source ref changed during run"
test -z "$end_worktree_state" || fail "source worktree changed during run"
test "$source_sha256" = "$(hash_file "$source_archive")" ||
  fail "source archive changed during run"
test "$offline_exec_sha256" = "$(hash_file "$offline_exec")" ||
  fail "offline executor changed during run"
test "$network_attestation_sha256" = "$(hash_file "$network_attestation")" ||
  fail "network isolation attestation changed during run"
test "$network_attestation_sha256" = \
    "$(hash_file "$evidence_dir/network-isolation-attestation.tsv")" ||
  fail "bundled network isolation attestation changed during run"
test "$observed_gcc_artifact_sha256" = \
    "$(hash_file "$OGI_GCC_ARTIFACT_PATH")" ||
  fail "GCC bundle changed during run"
test "$observed_sysroot_sha256" = \
    "$(hash_file "$OGI_SYSROOT_ARTIFACT_PATH")" ||
  fail "sysroot bundle changed during run"
check_toolchain >"$evidence_dir/toolchain-after.log" 2>&1 ||
  fail "toolchain lock postcheck"

{
  printf 'schema_version\t1\n'
  printf 'git_ref\t%s\n' "$release_commit"
  printf 'git_tree\t%s\n' "$release_tree"
  printf 'source_date_epoch\t%s\n' "$SOURCE_DATE_EPOCH"
  printf 'project_version\t%s\n' "$release_version"
  printf 'native_lane\t%s\n' "$native_lane"
  printf 'toolchain_id\t%s\n' "$toolchain_id"
  printf 'test_count_each_build\t%s\n' "$expected_tests"
  printf 'benchmark_target_count_each_build\t%s\n' \
    "$expected_benchmark_targets"
  printf 'detached_consumer_count\t%s\n' "$consumer_count"
  printf 'source_archive_sha256\t%s\n' "$source_sha256"
  printf 'sdk_archive_sha256\t%s\n' "$sdk_sha256"
  printf 'network_policy\t%s\n' "$network_policy"
  printf 'network_attestation_sha256\t%s\n' \
    "$network_attestation_sha256"
  printf 'network_probe_sha256\t%s\n' "$network_probe_sha256"
} >"$evidence_dir/candidate-identity.tsv"

"$OGI_RELEASE_CMAKE" -E copy \
  "$repository_root/cmake/release/toolchain-lock.tsv" \
  "$repository_root/cmake/release/third-party-provenance.tsv" \
  "$evidence_dir"
evidence_archive="$release_output/libogi-evidence-${release_version}.tar"
(cd "$release_output" && "$OGI_RELEASE_ARCHIVE_TOOL" \
  --sort=name --format=ustar --mtime="@$SOURCE_DATE_EPOCH" \
  --owner=0 --group=0 --numeric-owner --mode='u+rw,go+r-w,a+X' \
  -cf "$evidence_archive" evidence)
evidence_sha256=$(hash_file "$evidence_archive")

qualification_record="$release_output/libogi-qualification-${release_version}.tsv"
{
  printf 'schema_version\t1\n'
  printf 'git_ref\t%s\n' "$release_commit"
  printf 'git_tree\t%s\n' "$release_tree"
  printf 'source_date_epoch\t%s\n' "$SOURCE_DATE_EPOCH"
  printf 'project_version\t%s\n' "$release_version"
  printf 'native_lane\t%s\n' "$native_lane"
  printf 'toolchain_id\t%s\n' "$toolchain_id"
  printf 'test_count_each_build\t%s\n' "$expected_tests"
  printf 'benchmark_target_count_each_build\t%s\n' \
    "$expected_benchmark_targets"
  printf 'detached_consumer_count\t%s\n' "$consumer_count"
  printf 'source_archive_sha256\t%s\n' "$source_sha256"
  printf 'sdk_archive_sha256\t%s\n' "$sdk_sha256"
  printf 'evidence_archive_sha256\t%s\n' "$evidence_sha256"
  printf 'network_policy\t%s\n' "$network_policy"
  printf 'network_attestation_sha256\t%s\n' \
    "$network_attestation_sha256"
  printf 'network_probe_sha256\t%s\n' "$network_probe_sha256"
  printf 'qualification_state\tall-pre-metadata-gates-passed\n'
} >"$qualification_record"

SOURCE_DATE_EPOCH=$SOURCE_DATE_EPOCH "$OGI_RELEASE_CMAKE" \
  -DOUTPUT_DIR="$release_output" \
  -DPROJECT_VERSION="$release_version" \
  -DPROJECT_REF="$release_commit" \
  -DTOOLCHAIN_IDS="$toolchain_id" \
  -DGIT="$OGI_RELEASE_GIT" \
  -DARTIFACTS="$source_archive;$sdk_archive;$evidence_archive;$qualification_record" \
  -P "$script_dir/GenerateReleaseMetadata.cmake" ||
  fail "release metadata generation"

qualification_succeeded=true
printf '%s\n' "release qualification passed: $release_output"
