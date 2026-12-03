#!/bin/sh
set -eu

fail()
{
  printf 'FAIL: %s\n' "$*" >&2
  exit 1
}

sha256_file()
{
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  elif command -v sha256 >/dev/null 2>&1; then
    sha256 -q "$1"
  elif command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print $1}'
  else
    fail "no SHA-256 utility is available"
  fi
}

canonical_path()
{
  if command -v realpath >/dev/null 2>&1; then
    realpath "$1"
  else
    canonical_dir=$(CDPATH= cd -P "$(dirname "$1")" && pwd)
    printf '%s/%s\n' "$canonical_dir" "$(basename "$1")"
  fi
}

stat_mode()
{
  if stat -c '%a' "$1" >/dev/null 2>&1; then
    stat -c '%a' "$1"
  else
    stat -f '%Lp' "$1"
  fi
}

write_tree()
{
  tree_root=$1
  tree_output=$2
  [ -d "$tree_root" ] || fail "tree root is missing: $tree_root"
  find "$tree_root" -mindepth 1 -print | LC_ALL=C sort |
    while IFS= read -r tree_path; do
      tree_relative=${tree_path#"$tree_root"/}
      tree_mode=$(stat_mode "$tree_path")
      if [ -L "$tree_path" ]; then
        printf 'L\t%s\t%s\t%s\n' "$tree_mode" "$tree_relative" \
          "$(readlink "$tree_path")"
      elif [ -f "$tree_path" ]; then
        printf 'F\t%s\t%s\t%s\n' "$tree_mode" "$tree_relative" \
          "$(sha256_file "$tree_path")"
      elif [ -d "$tree_path" ]; then
        printf 'D\t%s\t%s\n' "$tree_mode" "$tree_relative"
      else
        printf 'O\t%s\t%s\n' "$tree_mode" "$tree_relative"
      fi
    done >"$tree_output"
}

write_source_tree()
{
  source_root=$1
  source_output=$2
  find "$source_root" \
      \( -path "$source_root/.git" -o -path "$source_root/build" \) -prune -o \
      -mindepth 1 -print | LC_ALL=C sort |
    while IFS= read -r source_path; do
      source_relative=${source_path#"$source_root"/}
      source_mode_value=$(stat_mode "$source_path")
      if [ -L "$source_path" ]; then
        printf 'L\t%s\t%s\t%s\n' "$source_mode_value" "$source_relative" \
          "$(readlink "$source_path")"
      elif [ -f "$source_path" ]; then
        printf 'F\t%s\t%s\t%s\n' "$source_mode_value" "$source_relative" \
          "$(sha256_file "$source_path")"
      elif [ -d "$source_path" ]; then
        printf 'D\t%s\t%s\n' "$source_mode_value" "$source_relative"
      else
        printf 'O\t%s\t%s\n' "$source_mode_value" "$source_relative"
      fi
    done >"$source_output"
}

tsv_value()
{
  awk -F '\t' -v wanted="$2" '$1 == wanted { print $2 }' "$1"
}

require_unique_tsv()
{
  awk -F '\t' '
    NF != 2 { printf "malformed row %d in %s\n", NR, FILENAME > "/dev/stderr"; bad = 1 }
    $1 == "" { printf "empty key at row %d in %s\n", NR, FILENAME > "/dev/stderr"; bad = 1 }
    seen[$1]++ { printf "duplicate key %s in %s\n", $1, FILENAME > "/dev/stderr"; bad = 1 }
    END { exit bad }
  ' "$1" || fail "invalid key/value TSV: $1"
}

xml_attribute()
{
  awk -v wanted="$2" '
    $0 ~ "^[[:space:]]*" wanted "=\"" {
      value = $0
      sub("^[[:space:]]*" wanted "=\"", "", value)
      sub("\".*$", "", value)
      print value
    }
  ' "$1"
}

script_dir=$(CDPATH= cd -P "$(dirname "$0")" && pwd)
default_root=$(CDPATH= cd -P "$script_dir/.." && pwd)
mode=tree
result_dir=
result_override=

case "${1:-}" in
  --result)
    [ "$#" -ge 2 ] || fail "usage: $0 --result <evidence-dir> [source-root]"
    mode=result
    result_dir=$2
    root=${3:-$default_root}
    ;;
  --candidate-result)
    [ "$#" -ge 2 ] || fail "usage: $0 --candidate-result <evidence-dir> [source-root]"
    mode=candidate
    result_dir=$2
    root=${3:-$default_root}
    ;;
  --staged-result)
    [ "$#" -ge 3 ] ||
      fail "usage: $0 --staged-result <result-file> <evidence-dir> [source-root]"
    mode=result
    result_override=$2
    result_dir=$3
    root=${4:-$default_root}
    ;;
  -*)
    fail "usage: $0 [source-root] | --result <evidence-dir> [source-root]"
    ;;
  *)
    root=${1:-$default_root}
    ;;
esac

root=$(canonical_path "$root")
matrix=$root/cmake/native-matrix.tsv
benchmarks=$root/cmake/native-benchmark-targets.txt
presets=$root/CMakePresets.json
workflow=$root/.github/workflows/native.yml
runner=$root/cmake/run-native-lane.sh
toolchain_lock=$root/cmake/release/toolchain-lock.tsv
toolchain_validator=$root/cmake/release/CheckToolchainLock.cmake
cmake_command=${OGI_RELEASE_CMAKE:-$(command -v cmake)}
git_command=${OGI_RELEASE_GIT:-$(command -v git)}
archive_tool=${OGI_RELEASE_ARCHIVE_TOOL:-$(command -v tar)}
cmake_command=$(canonical_path "$cmake_command")
git_command=$(canonical_path "$git_command")
archive_tool=$(canonical_path "$archive_tool")
ctest_command=$(canonical_path "$(dirname "$cmake_command")/ctest")

for required_file in "$matrix" "$benchmarks" "$presets" "$workflow" "$runner" \
    "$toolchain_lock" "$toolchain_validator"; do
  [ -f "$required_file" ] || fail "required native qualification file is missing: $required_file"
done
[ -x "$runner" ] || fail "native lane runner is not executable: $runner"
[ -x "$cmake_command" ] || fail "CMake is not executable: $cmake_command"
[ -x "$ctest_command" ] || fail "CTest is not adjacent to the selected CMake"
[ -x "$git_command" ] || fail "Git is not executable: $git_command"
[ -x "$archive_tool" ] || fail "archive tool is not executable: $archive_tool"

"$cmake_command" -DLOCK_FILE="$toolchain_lock" -DSOURCE_ROOT="$root" \
  -P "$toolchain_validator" >/dev/null || fail "toolchain lock validation failed"

awk -F '\t' '
  BEGIN {
    header = "preset\thost_os\tlibc\tbuild_type\tsanitizer\tstrict\texpected_tests\tevidence_status\tbenchmarks\trunner_label\ttoolchain_id"
    expected["freebsd-deb"] = "FreeBSD\tnot-linux\tDebug\tnone\tOFF\tpending\tunproven\tall\tfreebsd-x64\tfreebsd-x86_64-reflection-gcc"
    expected["freebsd-reldeb"] = "FreeBSD\tnot-linux\tRelWithDebInfo\tnone\tOFF\tpending\tunproven\tall\tfreebsd-x64\tfreebsd-x86_64-reflection-gcc"
    expected["freebsd-rel"] = "FreeBSD\tnot-linux\tRelease\tnone\tOFF\tpending\tunproven\tall\tfreebsd-x64\tfreebsd-x86_64-reflection-gcc"
    expected["freebsd-asan"] = "FreeBSD\tnot-linux\tDebug\tasan\tOFF\tpending\tunproven\tall\tfreebsd-x64\tfreebsd-x86_64-reflection-gcc"
    expected["freebsd-tsan"] = "FreeBSD\tnot-linux\tDebug\ttsan\tOFF\tpending\tunproven\tall\tfreebsd-x64\tfreebsd-x86_64-reflection-gcc"
    expected["linux-musl-deb"] = "Linux\tmusl\tDebug\tnone\tOFF\t112\tinventory-locked\tall\tlinux-musl-x64\tlinux-musl-x86_64-gcc17-20260530"
    expected["linux-musl-rel"] = "Linux\tmusl\tRelease\tnone\tOFF\t112\tinventory-locked\tall\tlinux-musl-x64\tlinux-musl-x86_64-gcc17-20260530"
    expected["linux-musl-asan"] = "Linux\tmusl\tDebug\tasan\tOFF\t99\tinventory-locked\tall\tlinux-musl-x64\tlinux-musl-x86_64-gcc17-20260530"
    expected["linux-musl-tsan"] = "Linux\tmusl\tDebug\ttsan\tOFF\t98\tinventory-locked\tall\tlinux-musl-x64\tlinux-musl-x86_64-gcc17-20260530"
    expected["linux-musl-ubsan"] = "Linux\tmusl\tDebug\tubsan\tOFF\t98\tinventory-locked\tall\tlinux-musl-x64\tlinux-musl-x86_64-gcc17-20260530"
    expected["linux-musl-strict"] = "Linux\tmusl\tDebug\tnone\tON\t25\tinventory-locked\tnone\tlinux-musl-x64\tlinux-musl-x86_64-gcc17-20260530"
    expected["linux-glibc-deb"] = "Linux\tglibc\tDebug\tnone\tOFF\tpending\tunproven\tall\tlinux-glibc-x64\tlinux-glibc-x86_64-reflection-gcc"
    expected["linux-glibc-rel"] = "Linux\tglibc\tRelease\tnone\tOFF\tpending\tunproven\tall\tlinux-glibc-x64\tlinux-glibc-x86_64-reflection-gcc"
    expected["linux-glibc-asan"] = "Linux\tglibc\tDebug\tasan\tOFF\tpending\tunproven\tall\tlinux-glibc-x64\tlinux-glibc-x86_64-reflection-gcc"
    expected["linux-glibc-tsan"] = "Linux\tglibc\tDebug\ttsan\tOFF\tpending\tunproven\tall\tlinux-glibc-x64\tlinux-glibc-x86_64-reflection-gcc"
    expected["linux-glibc-ubsan"] = "Linux\tglibc\tDebug\tubsan\tOFF\tpending\tunproven\tall\tlinux-glibc-x64\tlinux-glibc-x86_64-reflection-gcc"
  }
  NR == 1 {
    if ($0 != header) {
      printf "native matrix header is not exact\n" > "/dev/stderr"
      bad = 1
    }
    next
  }
  {
    if (NF != 11) {
      printf "native matrix row %d has %d fields, expected 11\n", NR, NF > "/dev/stderr"
      bad = 1
      next
    }
    if (seen[$1]++) {
      printf "duplicate native preset %s\n", $1 > "/dev/stderr"
      bad = 1
    }
    actual = $2 FS $3 FS $4 FS $5 FS $6 FS $7 FS $8 FS $9 FS $10 FS $11
    if (!($1 in expected)) {
      printf "unexpected native preset %s\n", $1 > "/dev/stderr"
      bad = 1
    } else if (actual != expected[$1]) {
      printf "native preset %s has stale platform/profile/count data\n", $1 > "/dev/stderr"
      bad = 1
    }
    rows++
  }
  END {
    for (preset in expected) {
      if (!(preset in seen)) {
        printf "missing native preset %s\n", preset > "/dev/stderr"
        bad = 1
      }
    }
    if (rows != 16) {
      printf "native matrix has %d rows, expected 16\n", rows > "/dev/stderr"
      bad = 1
    }
    exit bad
  }
' "$matrix" || fail "native matrix validation failed"

configure_presets=$(CDPATH= cd "$root" && "$cmake_command" --list-presets=configure) ||
  fail "CMake rejected configure presets"
build_presets=$(CDPATH= cd "$root" && "$cmake_command" --build --list-presets) ||
  fail "CMake rejected build presets"
test_presets=$(CDPATH= cd "$root" && "$ctest_command" --list-presets) ||
  fail "CTest rejected test presets"

matrix_presets=$(awk -F '\t' 'NR > 1 { print $1 }' "$matrix")
for preset in $matrix_presets; do
  printf '%s\n' "$configure_presets" |
    sed -n 's/^  "\([^"]*\)".*/\1/p' |
    grep -Fqx "$preset" || fail "missing configure preset: $preset"
  printf '%s\n' "$build_presets" |
    sed -n 's/^  "\([^"]*\)".*/\1/p' |
    grep -Fqx "$preset" || fail "missing build preset: $preset"
  printf '%s\n' "$test_presets" |
    sed -n 's/^  "\([^"]*\)".*/\1/p' |
    grep -Fqx "$preset" || fail "missing test preset: $preset"
done

awk '
  /^[[:space:]]*(#|$)/ { next }
  !/^ogi_common_bench_[a-z0-9_]+$/ {
    printf "invalid benchmark target at %s:%d\n", FILENAME, NR > "/dev/stderr"
    bad = 1
  }
  seen[$0]++ {
    printf "duplicate benchmark target %s\n", $0 > "/dev/stderr"
    bad = 1
  }
  { rows++ }
  END {
    if (rows != 13) {
      printf "benchmark manifest has %d rows, expected 13\n", rows > "/dev/stderr"
      bad = 1
    }
    exit bad
  }
' "$benchmarks" || fail "native benchmark manifest validation failed"

declared_benchmarks=$(awk '
  /^[[:space:]]*if\(OGI_ENABLE_STDLIB_BASELINES\)/ { exit }
  /add_executable\(ogi_common_bench_/ {
    line = $0
    sub(/^.*add_executable\(/, "", line)
    sub(/[[:space:]].*$/, "", line)
    print line
  }
' "$root/common/CMakeLists.txt" | LC_ALL=C sort)
manifest_benchmarks=$(awk '!/^[[:space:]]*(#|$)/ { print }' "$benchmarks" |
  LC_ALL=C sort)
[ "$declared_benchmarks" = "$manifest_benchmarks" ] ||
  fail "native benchmark manifest does not exactly cover unconditional benchmark targets"

workflow_rows=$(awk '
  $1 == "-" && $2 == "preset:" { preset = $3; next }
  $1 == "runner:" && preset != "" {
    print preset "\t" $2
    preset = ""
  }
' "$workflow" | LC_ALL=C sort)
matrix_rows=$(awk -F '\t' 'NR > 1 { print $1 "\t" $10 }' "$matrix" |
  LC_ALL=C sort)
[ "$workflow_rows" = "$matrix_rows" ] ||
  fail "workflow lane/runner rows do not exactly match native-matrix.tsv"

inventory_workflow_presets=$(awk '
  $1 == "inventory-native:" { section = "inventory"; next }
  $1 == "unproven-native:" { section = "unproven"; next }
  section == "inventory" && $1 == "-" && $2 == "preset:" { print $3 }
' "$workflow" | LC_ALL=C sort)
expected_inventory_presets=$(awk -F '\t' 'NR > 1 && $8 == "inventory-locked" { print $1 }' \
  "$matrix" | LC_ALL=C sort)
[ "$inventory_workflow_presets" = "$expected_inventory_presets" ] ||
  fail "routine workflow lanes do not exactly match inventory-locked matrix rows"
unproven_workflow_presets=$(awk '
  $1 == "unproven-native:" { section = "unproven"; next }
  section == "unproven" && $1 == "-" && $2 == "preset:" { print $3 }
' "$workflow" | LC_ALL=C sort)
expected_unproven_presets=$(awk -F '\t' 'NR > 1 && $8 == "unproven" { print $1 }' \
  "$matrix" | LC_ALL=C sort)
[ "$unproven_workflow_presets" = "$expected_unproven_presets" ] ||
  fail "manual workflow lanes do not exactly match unproven matrix rows"
grep -Fq "if: \${{ github.event_name == 'workflow_dispatch' && inputs.include_unproven }}" \
  "$workflow" || fail "unproven native lanes are not explicitly manual-only"

if grep -Eq '^[[:space:]]*pull_request:' "$workflow"; then
  fail "self-hosted native workflow must not execute pull-request code"
fi
workflow_actions=$(sed -n 's/^[[:space:]]*uses:[[:space:]]*//p' "$workflow")
[ -n "$workflow_actions" ] || fail "native workflow contains no pinned actions"
printf '%s\n' "$workflow_actions" | awk '
  !/^[^@[:space:]]+@[0-9a-f]{40}$/ {
    printf "workflow action is not pinned by a full commit: %s\n", $0 > "/dev/stderr"
    bad = 1
  }
  END { exit bad }
' || fail "native workflow action pin validation failed"
printf '%s\n' "$workflow_actions" |
  grep -Eq '^actions/checkout@[0-9a-f]{40}$' || fail "pinned checkout action is missing"
printf '%s\n' "$workflow_actions" |
  grep -Eq '^actions/upload-artifact@[0-9a-f]{40}$' || fail "pinned artifact upload action is missing"

if [ "$mode" = tree ]; then
  printf 'PASS: native matrix has 16 exact lanes, 13 benchmark targets, complete presets, and a pinned self-hosted workflow\n'
  exit 0
fi

result_dir=$(canonical_path "$result_dir")
if [ -n "$result_override" ]; then
  result=$(canonical_path "$result_override")
  [ "$(CDPATH= cd -P "$(dirname "$result")" && pwd)" = "$result_dir" ] ||
    fail "staged result must be a regular file inside the evidence directory"
  [ "$(basename "$result")" = result.pending.tsv ] ||
    fail "staged result must be named result.pending.tsv"
else
  result=$result_dir/result.tsv
fi
[ ! -e "$result_dir/failure.tsv" ] ||
  fail "native success evidence coexists with failure.tsv"
if [ "$mode" = result ] && [ -z "$result_override" ] &&
   [ -e "$result_dir/result.pending.tsv" ]; then
  fail "published native evidence coexists with a staged result"
fi
provenance=$result_dir/provenance.tsv
junit=$result_dir/ctest.junit.xml
artifact_manifest=$result_dir/artifacts.sha256
cache_copy=$result_dir/CMakeCache.txt
test_names=$result_dir/test-names.txt
ctest_log=$result_dir/ctest.log
source_identity=$result_dir/source-identity.log
source_tree_before=$result_dir/source-tree.before.tsv
source_tree_after=$result_dir/source-tree.after.tsv
toolchain_tree_before=$result_dir/toolchain-tree.before.tsv
toolchain_tree_after=$result_dir/toolchain-tree.after.tsv
toolchain_artifact_tree=$result_dir/toolchain-artifact-tree.tsv
sysroot_tree_before=$result_dir/sysroot-tree.before.tsv
sysroot_tree_after=$result_dir/sysroot-tree.after.tsv
sysroot_artifact_tree=$result_dir/sysroot-artifact-tree.tsv

for result_file in "$result" "$provenance" "$junit" "$artifact_manifest" \
    "$cache_copy" "$test_names" "$ctest_log" "$source_identity" \
    "$source_tree_before" "$source_tree_after" "$toolchain_tree_before" \
    "$toolchain_tree_after" "$toolchain_artifact_tree" \
    "$sysroot_tree_before" "$sysroot_tree_after" "$sysroot_artifact_tree"; do
  [ -f "$result_file" ] || fail "native result artifact is missing: $result_file"
done
require_unique_tsv "$result"
require_unique_tsv "$provenance"
require_unique_tsv "$source_identity"

awk -F '\t' -v final_mode="$mode" '
  BEGIN {
    split("schema preset host_os libc build_type sanitizer strict evidence_status toolchain_id toolchain_lock_status source_mode installed_tree_sha256 expected_tests listed_tests executed_tests failures disabled skipped benchmark_targets artifact_manifest_sha256", fields, " ")
    for (field_index in fields) expected[fields[field_index]] = 1
    expected_count = 20
    if (final_mode == "result") {
      expected["status"] = 1
      expected_count++
    }
  }
  NF != 2 { bad = 1 }
  !($1 in expected) {
    printf "unexpected result key: %s\n", $1 > "/dev/stderr"
    bad = 1
  }
  { rows++ }
  END {
    for (key in expected) {
      if (!seen[key]) {
        printf "missing result key: %s\n", key > "/dev/stderr"
        bad = 1
      }
    }
    if (rows != expected_count) {
      printf "result has %d rows, expected %d\n", rows, expected_count > "/dev/stderr"
      bad = 1
    }
    exit bad
  }
  { seen[$1] = 1 }
' "$result" || fail "native result schema is not exact"
[ "$(tsv_value "$result" schema)" = 1 ] || fail "unsupported native result schema"

result_preset=$(tsv_value "$result" preset)
matrix_row=$(awk -F '\t' -v wanted="$result_preset" 'NR > 1 && $1 == wanted { print }' "$matrix")
[ -n "$matrix_row" ] || fail "result names a preset outside the native matrix: $result_preset"
old_ifs=$IFS
tab=$(printf '\t')
IFS=$tab
set -- $matrix_row
IFS=$old_ifs
[ "$#" -eq 11 ] || fail "could not decode native matrix row for $result_preset"
expected_os=$2
expected_libc=$3
expected_build_type=$4
expected_sanitizer=$5
expected_strict=$6
expected_tests=$7
expected_evidence_status=$8
expected_benchmarks=$9
expected_runner_label=${10}
expected_toolchain_id=${11}

lock_row=$(awk -F '\t' -v wanted="$expected_toolchain_id" \
  'NR > 1 && $2 == wanted { print }' "$toolchain_lock")
[ -n "$lock_row" ] || fail "matrix toolchain id is absent from the toolchain lock"
IFS=$tab
set -- $lock_row
IFS=$old_ifs
[ "$#" -eq 40 ] || fail "could not decode toolchain lock row"
lock_status=$3
lock_system=$4
lock_processor=$5
lock_libc=$6
lock_target=$8
lock_source_commit=${12}
lock_bundle_sha=${14}
lock_tree_sha=${15}
lock_file_count=${16}
lock_symlink_count=${17}
lock_installed_bytes=${18}
lock_cxx_sha=${20}
lock_cc_sha=${22}
lock_ld_sha=${24}
lock_ar_sha=${25}
lock_ranlib_sha=${26}
lock_nm_sha=${27}
lock_readelf_sha=${28}
lock_strip_sha=${29}
lock_sysroot_identity=${30}
lock_sysroot_sha=${31}
lock_cmake_version=${32}
lock_cmake_sha=${33}
lock_git_sha=${35}
lock_archive_sha=${37}
lock_runner_digest=${38}

for pair in \
    "host_os:$expected_os" \
    "libc:$expected_libc" \
    "build_type:$expected_build_type" \
    "sanitizer:$expected_sanitizer" \
    "strict:$expected_strict" \
    "evidence_status:$expected_evidence_status" \
    "toolchain_id:$expected_toolchain_id" \
    "toolchain_lock_status:$lock_status" \
    "expected_tests:$expected_tests" \
    "failures:0" \
    "disabled:0" \
    "skipped:0"; do
  key=${pair%%:*}
  expected=${pair#*:}
  actual=$(tsv_value "$result" "$key")
  [ "$actual" = "$expected" ] ||
    fail "result $key is '$actual', expected '$expected'"
done

listed_tests=$(tsv_value "$result" listed_tests)
executed_tests=$(tsv_value "$result" executed_tests)
case "$expected_tests" in
  pending)
    case "$listed_tests" in
      ''|*[!0-9]*|0) fail "pending lane did not record a positive exact test count" ;;
    esac
    ;;
  *)
    [ "$listed_tests" = "$expected_tests" ] ||
      fail "listed test count is '$listed_tests', expected '$expected_tests'"
    ;;
esac
[ "$executed_tests" = "$listed_tests" ] ||
  fail "executed test count differs from the exact listed inventory"

if [ "$expected_benchmarks" = all ]; then
  [ "$(tsv_value "$result" benchmark_targets)" = 13 ] ||
    fail "full lane did not build all 13 benchmark targets"
else
  [ "$(tsv_value "$result" benchmark_targets)" = 0 ] ||
    fail "strict-only lane unexpectedly reports benchmark targets"
fi

if [ "$mode" = result ]; then
  if [ "$expected_evidence_status" = inventory-locked ] && [ "$lock_status" = locked ]; then
    expected_result_status=pass
  else
    expected_result_status=pass-unclaimed
  fi
  [ "$(tsv_value "$result" status)" = "$expected_result_status" ] ||
    fail "final native result does not have status=$expected_result_status"
else
  [ -z "$(tsv_value "$result" status)" ] ||
    fail "candidate native result must not claim a status before validation"
fi

junit_tests=$(xml_attribute "$junit" tests)
junit_failures=$(xml_attribute "$junit" failures)
junit_disabled=$(xml_attribute "$junit" disabled)
junit_skipped=$(xml_attribute "$junit" skipped)
[ "$junit_tests" = "$listed_tests" ] || fail "JUnit test count is not exact"
[ "$junit_failures" = 0 ] || fail "JUnit reports failures"
[ "$junit_disabled" = 0 ] || fail "JUnit reports disabled tests"
[ "$junit_skipped" = 0 ] || fail "JUnit reports skipped tests"
grep -Fq "100% tests passed, 0 tests failed out of $listed_tests" "$ctest_log" ||
  fail "CTest transcript lacks the exact all-pass summary"
if grep -Eq 'Not Run|\*\*\*Not Run|The following tests did not run' "$ctest_log"; then
  fail "CTest transcript contains a non-run test"
fi

name_count=$(awk 'NF { count++ } END { print count + 0 }' "$test_names")
[ "$name_count" = "$listed_tests" ] || fail "test-name inventory count is not exact"
awk 'seen[$0]++ { print "duplicate test name: " $0 > "/dev/stderr"; bad = 1 } END { exit bad }' \
  "$test_names" || fail "test-name inventory contains duplicates"

require_test_name()
{
  grep -Fqx "$1" "$test_names" ||
    fail "critical native test is absent from the exact inventory: $1"
}
for required_test in \
    dependency.native.matrix \
    dependency.release.toolchain_lock \
    dependency.release.third_party_provenance \
    dependency.headers.standalone \
    dependency.sources.consteval_only \
    dependency.strict.representative_sources \
    dependency.strict.compatibility_boundaries \
    dependency.strict.instantiation_manifest \
    dependency.package.relocated \
    dependency.benchmark.stdlib_isolation; do
  require_test_name "$required_test"
done
if [ "$expected_strict" = ON ]; then
  require_test_name dependency.consumer.reactor
  require_test_name dependency.evidence.reactor
  if grep -Eq '^common\.' "$test_names"; then
    fail "strict-only inventory unexpectedly contains common hosted tests"
  fi
else
  for required_test in \
      common.test_coro_reactor \
      common.test_active_io_registry \
      common.test_socket_io \
      common.test_sanitizer \
      common.test_runtime_plan \
      common.test_runtime_documentation_formulas \
      common.example_planned_runtime; do
    require_test_name "$required_test"
  done
  if [ "$expected_sanitizer" = none ]; then
    require_test_name dependency.consumer.reactor
    require_test_name dependency.evidence.reactor
  elif grep -Eq '^dependency\.(consumer|evidence)\.' "$test_names"; then
    fail "sanitizer inventory contains unsanitized strict-link evidence"
  fi
  if [ "$expected_sanitizer" = asan ]; then
    require_test_name common.test_sanitizer_intentional_overflow
    if [ "$expected_os" = FreeBSD ]; then
      require_test_name common.test_sanitizer_linuxulator_env
    fi
  elif grep -Fqx common.test_sanitizer_intentional_overflow "$test_names"; then
    fail "non-ASan inventory contains the ASan intentional-overflow test"
  fi
fi

current_matrix_sha=$(sha256_file "$matrix")
current_presets_sha=$(sha256_file "$presets")
current_benchmarks_sha=$(sha256_file "$benchmarks")
current_runner_sha=$(sha256_file "$runner")
current_validator_sha=$(sha256_file "$root/cmake/validate-native-matrix.sh")
current_toolchain_lock_sha=$(sha256_file "$toolchain_lock")
current_cmake_version=$("$cmake_command" --version | sed -n '1s/^cmake version //p')
for pair in \
    "preset:$result_preset" \
    "host_os:$expected_os" \
    "libc:$expected_libc" \
    "build_type:$expected_build_type" \
    "sanitizer:$expected_sanitizer" \
    "strict:$expected_strict" \
    "evidence_status:$expected_evidence_status" \
    "runner_label:$expected_runner_label" \
    "toolchain_id:$expected_toolchain_id" \
    "toolchain_lock_status:$lock_status" \
    "toolchain_lock_sha256:$current_toolchain_lock_sha" \
    "native_matrix_sha256:$current_matrix_sha" \
    "benchmark_manifest_sha256:$current_benchmarks_sha" \
    "cmake_presets_sha256:$current_presets_sha" \
    "runner_sha256:$current_runner_sha" \
    "validator_sha256:$current_validator_sha" \
    "cmake_version:$current_cmake_version"; do
  key=${pair%%:*}
  expected=${pair#*:}
  actual=$(tsv_value "$provenance" "$key")
  [ "$actual" = "$expected" ] ||
    fail "provenance $key is '$actual', expected '$expected'"
done

source_mode=$(tsv_value "$provenance" source_mode)
[ "$source_mode" = "$(tsv_value "$result" source_mode)" ] ||
  fail "source mode differs between result and provenance"
[ "$source_mode" = "$(tsv_value "$source_identity" mode)" ] ||
  fail "source identity log names a different mode"
cmp -s "$source_tree_before" "$source_tree_after" ||
  fail "source before/after manifests differ"
source_tree_sha=$(sha256_file "$source_tree_before")
[ "$source_tree_sha" = "$(tsv_value "$provenance" source_tree_sha256)" ] ||
  fail "source tree manifest digest differs from provenance"
[ "$source_tree_sha" = "$(tsv_value "$source_identity" source_tree_sha256)" ] ||
  fail "source identity log has a different tree digest"
[ "$(tsv_value "$source_identity" git_head)" = "$(tsv_value "$provenance" git_head)" ] ||
  fail "source identity Git HEAD differs from provenance"
[ "$(tsv_value "$source_identity" git_tree)" = "$(tsv_value "$provenance" git_tree)" ] ||
  fail "source identity Git tree differs from provenance"

validation_tmp=$(mktemp -d "${TMPDIR:-/tmp}/libogi-native-validation.XXXXXXXX")
cleanup_validation_tmp()
{
  "$cmake_command" -E remove_directory "$validation_tmp" >/dev/null 2>&1 || true
}
trap cleanup_validation_tmp EXIT HUP INT TERM
current_source_tree=$validation_tmp/source-tree.tsv
write_source_tree "$root" "$current_source_tree"
cmp -s "$source_tree_after" "$current_source_tree" ||
  fail "current source content differs from retained native evidence"

case "$source_mode" in
  git-checkout)
    [ "$(tsv_value "$provenance" git_status)" = clean ] ||
      fail "checkout evidence does not record clean Git status"
    checkout_root=$("$git_command" -C "$root" rev-parse --show-toplevel)
    [ "$(canonical_path "$checkout_root")" = "$root" ] ||
      fail "result source root is not the recorded checkout root"
    [ "$("$git_command" -C "$root" rev-parse HEAD)" = "$(tsv_value "$provenance" git_head)" ] ||
      fail "source HEAD differs from the recorded native result"
    [ "$("$git_command" -C "$root" rev-parse 'HEAD^{tree}')" = "$(tsv_value "$provenance" git_tree)" ] ||
      fail "source tree object differs from the recorded native result"
    [ -z "$("$git_command" -C "$root" status --porcelain=v1 --untracked-files=all)" ] ||
      fail "source tree is dirty while validating native evidence"
    [ "$(tsv_value "$provenance" source_archive_path)" = MISSING ] ||
      fail "checkout evidence unexpectedly names a source archive"
    [ "$(tsv_value "$provenance" archive_commit_verified)" = not-applicable ] ||
      fail "checkout evidence has an archive commit claim"
    [ "$(tsv_value "$provenance" archive_tree_verified)" = not-applicable ] ||
      fail "checkout evidence has an archive tree claim"
    ;;
  source-archive)
    [ "$(tsv_value "$provenance" git_status)" = archive-exact ] ||
      fail "archive evidence does not record exact-extraction status"
    source_archive=$(tsv_value "$provenance" source_archive_path)
    [ -f "$source_archive" ] || fail "recorded source archive is unavailable"
    [ "$(sha256_file "$source_archive")" = "$(tsv_value "$provenance" source_archive_sha256)" ] ||
      fail "source archive digest differs from provenance"
    embedded_archive_head=$("$git_command" get-tar-commit-id <"$source_archive") ||
      fail "source archive lacks an embedded Git commit"
    [ "$embedded_archive_head" = "$(tsv_value "$provenance" git_head)" ] ||
      fail "source archive embedded commit differs from provenance"
    [ "$(tsv_value "$provenance" archive_commit_verified)" = yes ] &&
      [ "$(tsv_value "$source_identity" archive_commit_verified)" = yes ] ||
      fail "source archive commit identity is not verified"
    [ "$(tsv_value "$provenance" archive_tree_verified)" = yes ] &&
      [ "$(tsv_value "$source_identity" archive_tree_verified)" = yes ] ||
      fail "source archive tree identity is not verified"
    ;;
  *) fail "unsupported source mode: $source_mode" ;;
esac

compiler=$(tsv_value "$provenance" compiler_path)
[ -x "$compiler" ] || fail "recorded compiler is not executable: $compiler"
[ "$(sha256_file "$compiler")" = "$(tsv_value "$provenance" compiler_sha256)" ] ||
  fail "compiler digest changed"
cc=$(tsv_value "$provenance" cc_path)
[ -x "$cc" ] || fail "recorded C compiler is not executable: $cc"
[ "$(sha256_file "$cc")" = "$(tsv_value "$provenance" cc_sha256)" ] ||
  fail "C compiler digest changed"
[ "$lock_cxx_sha" = MISSING ] ||
  [ "$(tsv_value "$provenance" compiler_sha256)" = "$lock_cxx_sha" ] ||
  fail "compiler digest does not match the selected lock"
[ "$lock_cc_sha" = MISSING ] ||
  [ "$(tsv_value "$provenance" cc_sha256)" = "$lock_cc_sha" ] ||
  fail "C compiler digest does not match the selected lock"
toolchain_file=$(tsv_value "$provenance" toolchain_file)
[ -f "$toolchain_file" ] || fail "recorded toolchain file is unavailable"
[ "$(sha256_file "$toolchain_file")" = "$(tsv_value "$provenance" toolchain_file_sha256)" ] ||
  fail "toolchain file digest changed"

toolchain_root=$(canonical_path "$(tsv_value "$provenance" toolchain_root)")
current_toolchain_tree=$validation_tmp/toolchain-tree.tsv
write_tree "$toolchain_root" "$current_toolchain_tree"
cmp -s "$toolchain_tree_before" "$toolchain_tree_after" ||
  fail "toolchain before/after manifests differ"
cmp -s "$toolchain_tree_after" "$current_toolchain_tree" ||
  fail "current installed toolchain differs from retained evidence"
installed_tree_sha=$(sha256_file "$toolchain_tree_before")
[ "$installed_tree_sha" = "$(tsv_value "$provenance" installed_tree_sha256)" ] ||
  fail "installed toolchain digest differs from provenance"
[ "$installed_tree_sha" = "$(tsv_value "$result" installed_tree_sha256)" ] ||
  fail "installed toolchain digest differs from result.tsv"
[ "$lock_tree_sha" = MISSING ] || [ "$installed_tree_sha" = "$lock_tree_sha" ] ||
  fail "installed toolchain digest differs from selected lock"
installed_file_count=$(awk -F '\t' '$1 == "F" { n++ } END { print n + 0 }' \
  "$toolchain_tree_before")
installed_symlink_count=$(awk -F '\t' '$1 == "L" { n++ } END { print n + 0 }' \
  "$toolchain_tree_before")
installed_bytes=$(find "$toolchain_root" -type f -print |
  while IFS= read -r installed_file; do
    if stat -c '%s' "$installed_file" >/dev/null 2>&1; then
      stat -c '%s' "$installed_file"
    else
      stat -f '%z' "$installed_file"
    fi
  done | awk '{ total += $1 } END { printf "%.0f\n", total + 0 }')
[ "$installed_file_count" = "$(tsv_value "$provenance" installed_file_count)" ] ||
  fail "installed toolchain file count differs from provenance"
[ "$installed_symlink_count" = "$(tsv_value "$provenance" installed_symlink_count)" ] ||
  fail "installed toolchain symlink count differs from provenance"
[ "$installed_bytes" = "$(tsv_value "$provenance" installed_bytes)" ] ||
  fail "installed toolchain byte count differs from provenance"
[ "$lock_file_count" = MISSING ] || [ "$installed_file_count" = "$lock_file_count" ] ||
  fail "installed toolchain file count differs from selected lock"
[ "$lock_symlink_count" = MISSING ] || [ "$installed_symlink_count" = "$lock_symlink_count" ] ||
  fail "installed toolchain symlink count differs from selected lock"
if [ "$lock_status" = locked ]; then
  [ "$installed_bytes" = "$lock_installed_bytes" ] ||
    fail "installed toolchain byte count differs from selected lock"
fi

gcc_artifact=$(tsv_value "$provenance" gcc_artifact_path)
if [ "$gcc_artifact" = MISSING ]; then
  [ "$(tsv_value "$provenance" gcc_artifact_verified)" = no ] ||
    fail "missing GCC artifact was marked verified"
  [ "$(tsv_value "$provenance" toolchain_artifact_binding)" = unavailable ] ||
    fail "missing GCC artifact was marked tree-bound"
  [ ! -s "$toolchain_artifact_tree" ] ||
    fail "missing GCC artifact has a nonempty content manifest"
else
  [ -f "$gcc_artifact" ] || fail "recorded GCC artifact is unavailable"
  gcc_artifact_sha=$(sha256_file "$gcc_artifact")
  [ "$gcc_artifact_sha" = "$(tsv_value "$provenance" gcc_artifact_sha256)" ] ||
    fail "GCC artifact digest changed"
  [ "$lock_bundle_sha" = MISSING ] || [ "$gcc_artifact_sha" = "$lock_bundle_sha" ] ||
    fail "GCC artifact digest differs from selected lock"
  [ "$(tsv_value "$provenance" toolchain_artifact_binding)" = exact ] ||
    fail "GCC artifact is not recorded as exact-tree bound"
  cmp -s "$toolchain_artifact_tree" "$toolchain_tree_before" ||
    fail "GCC artifact content differs from installed toolchain"
fi

for selected_pair in \
    "selected_ld:$lock_ld_sha" \
    "selected_ar:$lock_ar_sha" \
    "selected_ranlib:$lock_ranlib_sha" \
    "selected_nm:$lock_nm_sha" \
    "selected_readelf:$lock_readelf_sha" \
    "selected_strip:$lock_strip_sha"; do
  selected_key=${selected_pair%%:*}
  selected_lock_sha=${selected_pair#*:}
  selected_path=$(tsv_value "$provenance" "${selected_key}_path")
  selected_sha=$(tsv_value "$provenance" "${selected_key}_sha256")
  [ -x "$selected_path" ] || fail "$selected_key is unavailable"
  [ "$(sha256_file "$selected_path")" = "$selected_sha" ] ||
    fail "$selected_key digest changed"
  [ "$selected_lock_sha" = MISSING ] || [ "$selected_sha" = "$selected_lock_sha" ] ||
    fail "$selected_key digest differs from selected lock"
done
for configured_key in ar ranlib linker nm readelf strip; do
  configured_path=$(tsv_value "$provenance" "${configured_key}_path")
  configured_sha=$(tsv_value "$provenance" "${configured_key}_sha256")
  [ -x "$configured_path" ] || fail "configured $configured_key is unavailable"
  [ "$(sha256_file "$configured_path")" = "$configured_sha" ] ||
    fail "configured $configured_key digest changed"
done

for host_tool_pair in \
    "cmake:$cmake_command:$lock_cmake_sha" \
    "git:$git_command:$lock_git_sha" \
    "archive_tool:$archive_tool:$lock_archive_sha"; do
  host_key=${host_tool_pair%%:*}
  host_rest=${host_tool_pair#*:}
  host_path=${host_rest%%:*}
  host_lock_sha=${host_rest#*:}
  [ "$(tsv_value "$provenance" "${host_key}_path")" = "$host_path" ] ||
    fail "$host_key path differs from the selected qualification tool"
  host_sha=$(sha256_file "$host_path")
  [ "$host_sha" = "$(tsv_value "$provenance" "${host_key}_sha256")" ] ||
    fail "$host_key digest differs from provenance"
  [ "$host_lock_sha" = MISSING ] || [ "$host_sha" = "$host_lock_sha" ] ||
    fail "$host_key digest differs from selected lock"
done
[ "$lock_cmake_version" = MISSING ] || [ "$current_cmake_version" = "$lock_cmake_version" ] ||
  fail "CMake version differs from selected lock"

sysroot_root=$(tsv_value "$provenance" sysroot_root)
sysroot_artifact=$(tsv_value "$provenance" sysroot_artifact_path)
if [ "$sysroot_artifact" = MISSING ]; then
  [ "$(tsv_value "$provenance" sysroot_artifact_binding)" = unavailable ] ||
    fail "missing sysroot artifact was marked tree-bound"
  [ ! -s "$sysroot_tree_before" ] && [ ! -s "$sysroot_tree_after" ] &&
    [ ! -s "$sysroot_artifact_tree" ] ||
    fail "missing sysroot artifact has a nonempty tree manifest"
else
  [ -f "$sysroot_artifact" ] || fail "recorded sysroot artifact is unavailable"
  sysroot_sha=$(sha256_file "$sysroot_artifact")
  [ "$sysroot_sha" = "$(tsv_value "$provenance" sysroot_sha256)" ] ||
    fail "sysroot artifact digest changed"
  [ "$lock_sysroot_sha" = MISSING ] || [ "$sysroot_sha" = "$lock_sysroot_sha" ] ||
    fail "sysroot artifact digest differs from selected lock"
  sysroot_root=$(canonical_path "$sysroot_root")
  current_sysroot_tree=$validation_tmp/sysroot-tree.tsv
  write_tree "$sysroot_root" "$current_sysroot_tree"
  cmp -s "$sysroot_tree_before" "$sysroot_tree_after" ||
    fail "sysroot before/after manifests differ"
  cmp -s "$sysroot_tree_after" "$current_sysroot_tree" ||
    fail "current sysroot differs from retained evidence"
  cmp -s "$sysroot_artifact_tree" "$sysroot_tree_before" ||
    fail "sysroot artifact content differs from compiler sysroot"
  [ "$(tsv_value "$provenance" sysroot_artifact_binding)" = exact ] ||
    fail "sysroot artifact is not recorded as exact-tree bound"
  [ "$(tsv_value "$provenance" compiler_sysroot)" = "$sysroot_root" ] ||
    fail "configured compiler does not use the retained sysroot root"
fi

if [ "$lock_status" = locked ]; then
  [ "$(tsv_value "$provenance" gcc_artifact_verified)" = yes ] ||
    fail "locked lane lacks a verified GCC artifact"
  [ "$(tsv_value "$provenance" toolchain_artifact_binding)" = exact ] ||
    fail "locked lane lacks exact GCC bundle binding"
  [ "$(tsv_value "$provenance" sysroot_artifact_binding)" = exact ] ||
    fail "locked lane lacks exact sysroot binding"
  [ "$(tsv_value "$provenance" gcc_source_status)" = verified-clean ] ||
    fail "locked lane lacks a verified GCC source checkout"
  [ "$(tsv_value "$provenance" gcc_source_commit)" = "$lock_source_commit" ] ||
    fail "GCC source commit differs from selected lock"
  gcc_source_root=$(canonical_path "$(tsv_value "$provenance" gcc_source_root)")
  [ "$("$git_command" -C "$gcc_source_root" rev-parse HEAD)" = "$lock_source_commit" ] ||
    fail "GCC source checkout differs from selected lock"
  [ -z "$("$git_command" -C "$gcc_source_root" status --porcelain=v1 --untracked-files=all)" ] ||
    fail "GCC source checkout is dirty"
  [ "$(tsv_value "$provenance" sysroot_identity)" = "$lock_sysroot_identity" ] ||
    fail "sysroot identity differs from selected lock"
  [ "$(tsv_value "$provenance" runner_image_digest)" = "$lock_runner_digest" ] ||
    fail "runner image digest differs from selected lock"
fi

[ "$(sha256_file "$cache_copy")" = "$(tsv_value "$provenance" cmake_cache_sha256)" ] ||
  fail "copied CMake cache digest does not match provenance"

cache_value()
{
  sed -n "s/^$2:[^=]*=//p" "$1" | sed -n '1p'
}

[ "$(cache_value "$cache_copy" CMAKE_BUILD_TYPE)" = "$expected_build_type" ] ||
  fail "configured build type does not match the matrix"
[ "$(cache_value "$cache_copy" OGI_LINUX_LIBC)" = "$expected_libc" ] ||
  fail "configured libc does not match the matrix"
[ "$(cache_value "$cache_copy" OGI_SANITIZER_EFFECTIVE)" = "$expected_sanitizer" ] ||
  fail "configured sanitizer does not match the matrix"
[ "$(cache_value "$cache_copy" OGI_SANITIZER)" = "$expected_sanitizer" ] ||
  fail "requested sanitizer does not match the matrix"
[ "$(cache_value "$cache_copy" OGI_STRICT_RUNTIME)" = "$expected_strict" ] ||
  fail "configured strict setting does not match the matrix"
[ "$(cache_value "$cache_copy" BUILD_TESTING)" = ON ] ||
  fail "native result was configured without tests"
[ "$(cache_value "$cache_copy" OGI_ENABLE_STDLIB_BASELINES)" = OFF ] ||
  fail "native result enabled hosted stdlib baselines"
if [ "$expected_sanitizer" = none ] &&
   [ -n "$(cache_value "$cache_copy" CMAKE_BUILD_RPATH)" ]; then
  fail "unsanitized native result configured a build RPATH"
fi
configured_compiler=$(canonical_path "$(cache_value "$cache_copy" CMAKE_CXX_COMPILER)")
[ "$configured_compiler" = "$compiler" ] ||
  fail "provenance compiler is not the compiler selected by CMake"
target_triple=$(cache_value "$cache_copy" OGI_TARGET_TRIPLE)
[ "$target_triple" = "$(tsv_value "$provenance" target_triple)" ] ||
  fail "target triple differs between CMake and provenance"
case "$target_triple" in
  x86_64-*) ;;
  *) fail "native matrix currently qualifies only x86-64, got $target_triple" ;;
esac
[ "$lock_target" = MISSING ] || [ "$target_triple" = "$lock_target" ] ||
  fail "target triple differs from selected lock"
[ "$lock_system" = "$expected_os" ] || fail "toolchain lock OS differs from matrix"
[ "$lock_processor" = x86_64 ] || fail "toolchain lock processor differs from matrix"
if [ "$expected_os" = Linux ]; then
  [ "$lock_libc" = "$expected_libc" ] || fail "toolchain lock libc differs from matrix"
fi
[ "$(uname -s)" = "$expected_os" ] || fail "result is being validated on the wrong native OS"

manifest_count=0
manifest_names=
while read -r digest artifact_name; do
  [ -n "$digest" ] || continue
  case "$artifact_name" in
    ''|*/*|..|.*) fail "unsafe artifact-manifest name: $artifact_name" ;;
  esac
  artifact_path=$result_dir/$artifact_name
  [ -f "$artifact_path" ] || fail "hashed native artifact is missing: $artifact_name"
  [ "$(sha256_file "$artifact_path")" = "$digest" ] ||
    fail "native artifact digest mismatch: $artifact_name"
  manifest_names="${manifest_names}${artifact_name}
"
  manifest_count=$((manifest_count + 1))
done < "$artifact_manifest"
[ "$manifest_count" = 19 ] || fail "artifact manifest has $manifest_count rows, expected 19"
expected_manifest_names='configure.log
build.log
benchmark-build.log
toolchain-lock.log
toolchain-tree.before.tsv
toolchain-tree.after.tsv
toolchain-artifact-tree.tsv
sysroot-tree.before.tsv
sysroot-tree.after.tsv
sysroot-artifact-tree.tsv
source-identity.log
source-tree.before.tsv
source-tree.after.tsv
test-inventory.txt
test-names.txt
ctest.log
ctest.junit.xml
CMakeCache.txt
provenance.tsv
'
[ "$manifest_names" = "$expected_manifest_names" ] ||
  fail "artifact manifest names/order are not exact"
[ "$(sha256_file "$artifact_manifest")" = "$(tsv_value "$result" artifact_manifest_sha256)" ] ||
  fail "artifact manifest digest differs from result.tsv"

cleanup_validation_tmp
trap - EXIT HUP INT TERM
printf 'PASS: %s has %s/%s tests, no skips, exact profile provenance, and 19 verified artifacts\n' \
  "$result_preset" "$listed_tests" "$listed_tests"
