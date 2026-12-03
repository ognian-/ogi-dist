#!/bin/sh
set -eu

umask 022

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

stat_mode()
{
  if stat -c '%a' "$1" >/dev/null 2>&1; then
    stat -c '%a' "$1"
  else
    stat -f '%Lp' "$1"
  fi
}

stat_size()
{
  if stat -c '%s' "$1" >/dev/null 2>&1; then
    stat -c '%s' "$1"
  else
    stat -f '%z' "$1"
  fi
}

write_toolchain_tree()
{
  tree_root=$1
  tree_output=$2
  [ -d "$tree_root" ] || fail "toolchain installation root is missing: $tree_root"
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
      source_entry_mode=$(stat_mode "$source_path")
      if [ -L "$source_path" ]; then
        printf 'L\t%s\t%s\t%s\n' "$source_entry_mode" "$source_relative" \
          "$(readlink "$source_path")"
      elif [ -f "$source_path" ]; then
        printf 'F\t%s\t%s\t%s\n' "$source_entry_mode" "$source_relative" \
          "$(sha256_file "$source_path")"
      elif [ -d "$source_path" ]; then
        printf 'D\t%s\t%s\n' "$source_entry_mode" "$source_relative"
      else
        printf 'O\t%s\t%s\n' "$source_entry_mode" "$source_relative"
      fi
    done >"$source_output"
}

extract_single_prefix_manifest()
{
  archive_path=$1
  manifest_output=$2
  reference_directory=$3
  archive_label=$4
  members_output=$reference_directory/members.txt
  extract_directory=$reference_directory/extract

  mkdir -p "$extract_directory"
  "$archive_tool" -tf "$archive_path" >"$members_output"
  archive_root_name=$(sed -n '1{s,/.*,,;p;}' "$members_output")
  [ -n "$archive_root_name" ] || fail "$archive_label archive is empty"
  awk -v prefix="$archive_root_name" -v label="$archive_label" '
    $0 ~ /^\// || $0 ~ /\/\// || $0 ~ /(^|\/)\.($|\/)/ ||
        $0 ~ /(^|\/)\.\.($|\/)/ {
      print label " archive contains unsafe member: " $0 > "/dev/stderr"
      bad = 1
    }
    $0 != prefix && $0 != prefix "/" && index($0, prefix "/") != 1 {
      print label " archive escaped its single prefix: " $0 > "/dev/stderr"
      bad = 1
    }
    seen[$0]++ {
      print label " archive repeats member: " $0 > "/dev/stderr"
      bad = 1
    }
    { count++ }
    END { if (count == 0) bad = 1; exit bad }
  ' "$members_output" || fail "$archive_label archive topology is unsafe"
  "$archive_tool" -xf "$archive_path" -C "$extract_directory"
  archive_content_root=$extract_directory/$archive_root_name
  [ -d "$archive_content_root" ] ||
    fail "$archive_label archive does not contain a directory root"
  write_toolchain_tree "$archive_content_root" "$manifest_output"
}

compiler_program()
{
  selected_program=$("$1" "-print-prog-name=$2")
  case "$selected_program" in
    /*) ;;
    *) selected_program=$(command -v "$selected_program") ;;
  esac
  canonical_path "$selected_program"
}

match_locked_digest()
{
  observed_digest=$1
  locked_digest=$2
  digest_label=$3
  if [ "$locked_digest" != MISSING ] &&
     [ "$observed_digest" != "$locked_digest" ]; then
    fail "$digest_label does not match the selected toolchain lock"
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

cache_value()
{
  sed -n "s/^$2:[^=]*=//p" "$1" | sed -n '1p'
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

record()
{
  record_value=$(printf '%s' "$2" | tr '\t\r\n' '   ')
  printf '%s\t%s\n' "$1" "$record_value" >>"$provenance"
}

record_tool()
{
  tool_key=$1
  tool_path=$2
  [ -x "$tool_path" ] || fail "$tool_key tool is not executable: $tool_path"
  tool_path=$(canonical_path "$tool_path")
  tool_version=$("$tool_path" --version 2>&1 | sed -n '1p')
  record "${tool_key}_path" "$tool_path"
  record "${tool_key}_sha256" "$(sha256_file "$tool_path")"
  record "${tool_key}_version" "$tool_version"
}

run_logged()
{
  lane_stage=$1
  log_file=$2
  shift 2
  if {
    printf 'command'
    for command_arg in "$@"; do
      printf '\t%s' "$command_arg"
    done
    printf '\n'
    "$@"
  } >"$log_file" 2>&1; then
    cat "$log_file"
  else
    command_status=$?
    cat "$log_file" >&2
    return "$command_status"
  fi
}

script_dir=$(CDPATH= cd -P "$(dirname "$0")" && pwd)
root=$(CDPATH= cd -P "$script_dir/.." && pwd)
matrix=$root/cmake/native-matrix.tsv
benchmark_manifest=$root/cmake/native-benchmark-targets.txt
validator=$root/cmake/validate-native-matrix.sh
preset=${1:-}

cmake_command=${OGI_RELEASE_CMAKE:-$(command -v cmake)}
git_command=${OGI_RELEASE_GIT:-$(command -v git)}
archive_tool=${OGI_RELEASE_ARCHIVE_TOOL:-$(command -v tar)}
cmake_command=$(canonical_path "$cmake_command")
git_command=$(canonical_path "$git_command")
archive_tool=$(canonical_path "$archive_tool")
[ -x "$cmake_command" ] || fail "CMake is not executable: $cmake_command"
[ -x "$git_command" ] || fail "Git is not executable: $git_command"
[ -x "$archive_tool" ] || fail "archive tool is not executable: $archive_tool"
ctest_command=$(canonical_path "$(dirname "$cmake_command")/ctest")
[ -x "$ctest_command" ] ||
  fail "CTest is not adjacent to the selected CMake: $ctest_command"

if [ "$preset" = --validate-only ]; then
  exec "$validator" "$root"
fi
[ "$#" -eq 1 ] || fail "usage: $0 <native-lane-preset> | --validate-only"

"$validator" "$root"
matrix_row=$(awk -F '\t' -v wanted="$preset" 'NR > 1 && $1 == wanted { print }' "$matrix")
[ -n "$matrix_row" ] || fail "preset is not a declared native lane: $preset"
tab=$(printf '\t')
old_ifs=$IFS
IFS=$tab
set -- $matrix_row
IFS=$old_ifs
[ "$#" -eq 11 ] || fail "could not decode the native matrix row for $preset"
host_os=$2
expected_libc=$3
build_type=$4
sanitizer=$5
strict=$6
expected_tests=$7
evidence_status=$8
benchmark_mode=$9
runner_label=${10}
toolchain_id=${11}

toolchain_lock=$root/cmake/release/toolchain-lock.tsv
toolchain_validator=$root/cmake/release/CheckToolchainLock.cmake
[ -f "$toolchain_lock" ] || fail "toolchain lock is missing: $toolchain_lock"
[ -f "$toolchain_validator" ] || fail "toolchain lock validator is missing: $toolchain_validator"
lock_row=$(awk -F '\t' -v wanted="$toolchain_id" 'NR > 1 && $2 == wanted { print }' "$toolchain_lock")
[ -n "$lock_row" ] || fail "native matrix selects an unknown toolchain: $toolchain_id"
IFS=$tab
set -- $lock_row
IFS=$old_ifs
[ "$#" -eq 40 ] || fail "could not decode the toolchain lock row for $toolchain_id"
lock_status=$3
lock_system=$4
lock_processor=$5
lock_libc=$6
lock_target=$8
lock_source_commit=${12}
lock_source_status=${13}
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
case "$lock_status" in
  locked|candidate|unavailable) ;;
  *) fail "invalid toolchain lock status for $toolchain_id: $lock_status" ;;
esac
[ "$lock_system" = "$host_os" ] || fail "toolchain lock system does not match the native matrix"
[ "$lock_processor" = x86_64 ] || fail "toolchain lock processor is not x86_64"
if [ "$host_os" = Linux ]; then
  [ "$lock_libc" = "$expected_libc" ] || fail "toolchain lock libc does not match the native matrix"
fi

actual_os=$(uname -s)
[ "$actual_os" = "$host_os" ] ||
  fail "$preset requires native $host_os, but this host is $actual_os"

jobs=${OGI_NATIVE_JOBS:-}
if [ -z "$jobs" ]; then
  if command -v nproc >/dev/null 2>&1; then
    jobs=$(nproc)
  elif command -v sysctl >/dev/null 2>&1; then
    jobs=$(sysctl -n hw.ncpu)
  else
    jobs=1
  fi
fi
case "$jobs" in
  ''|*[!0-9]*|0) fail "OGI_NATIVE_JOBS must be a positive integer" ;;
esac

results=${OGI_NATIVE_RESULTS_DIR:-$root/build/native-results/$preset}
case "$results" in
  /*) ;;
  *) results=$root/$results ;;
esac
if [ -e "$results" ]; then
  fail "native evidence directory already exists; choose a new OGI_NATIVE_RESULTS_DIR: $results"
fi
mkdir -p "$results"
results=$(canonical_path "$results")
failure=$results/failure.tsv
staged_result=$results/result.pending.tsv
source_identity_log=$results/source-identity.log
source_tree_before=$results/source-tree.before.tsv
source_tree_after=$results/source-tree.after.tsv
archive_reference_dir=
gcc_reference_dir=
sysroot_reference_dir=
lane_stage=preflight
lane_status=pending

finish()
{
  finish_status=$?
  for cleanup_dir in "$archive_reference_dir" "$gcc_reference_dir" \
      "$sysroot_reference_dir"; do
    [ -n "$cleanup_dir" ] || continue
    case "$cleanup_dir" in
      "${TMPDIR:-/tmp}"/libogi-native-source.*|\
      "${TMPDIR:-/tmp}"/libogi-native-gcc.*|\
      "${TMPDIR:-/tmp}"/libogi-native-sysroot.*)
        "$cmake_command" -E remove_directory "$cleanup_dir" >/dev/null 2>&1 || true
        ;;
      *)
        printf 'refusing to clean unexpected temporary directory: %s\n' \
          "$cleanup_dir" >&2
        ;;
    esac
  done
  if [ "$lane_status" != pass ] && [ "$lane_status" != pass-unclaimed ]; then
    if [ -e "$staged_result" ]; then
      "$cmake_command" -E rm -f "$staged_result" >/dev/null 2>&1 || true
    fi
    {
      printf 'schema\t1\n'
      printf 'preset\t%s\n' "$preset"
      printf 'stage\t%s\n' "$lane_stage"
      printf 'exit_code\t%s\n' "$finish_status"
      printf 'status\tfail\n'
    } >"$failure"
  fi
}
trap finish EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

gcc_artifact=MISSING
gcc_artifact_sha=MISSING
if [ -n "${OGI_GCC_ARTIFACT_PATH:-}" ]; then
  [ -f "$OGI_GCC_ARTIFACT_PATH" ] ||
    fail "OGI_GCC_ARTIFACT_PATH is not a regular file: $OGI_GCC_ARTIFACT_PATH"
  gcc_artifact=$(canonical_path "$OGI_GCC_ARTIFACT_PATH")
  gcc_artifact_sha=$(sha256_file "$gcc_artifact")
fi
sysroot_artifact=MISSING
sysroot_artifact_sha=MISSING
if [ -n "${OGI_SYSROOT_ARTIFACT_PATH:-}" ]; then
  [ -f "$OGI_SYSROOT_ARTIFACT_PATH" ] ||
    fail "OGI_SYSROOT_ARTIFACT_PATH is not a regular file: $OGI_SYSROOT_ARTIFACT_PATH"
  sysroot_artifact=$(canonical_path "$OGI_SYSROOT_ARTIFACT_PATH")
  sysroot_artifact_sha=$(sha256_file "$sysroot_artifact")
fi
observed_runner_digest=${OGI_RUNNER_IMAGE_DIGEST:-MISSING}
observed_source_commit=${OGI_GCC_SOURCE_COMMIT:-MISSING}
observed_sysroot_identity=${OGI_SYSROOT_ID:-MISSING}
gcc_source_root=${OGI_GCC_SOURCE_ROOT:-MISSING}
expected_toolchain_root=${OGI_TOOLCHAIN_ROOT:-MISSING}
sysroot_root=${OGI_SYSROOT_ROOT:-MISSING}
release_cxx=${OGI_RELEASE_CXX:-MISSING}

if [ "$lock_status" = locked ]; then
  [ "$gcc_artifact_sha" != MISSING ] ||
    fail "locked toolchain requires OGI_GCC_ARTIFACT_PATH"
  [ "$sysroot_artifact_sha" != MISSING ] ||
    fail "locked toolchain requires OGI_SYSROOT_ARTIFACT_PATH"
  [ "$observed_runner_digest" != MISSING ] ||
    fail "locked toolchain requires OGI_RUNNER_IMAGE_DIGEST"
  [ "$observed_source_commit" != MISSING ] ||
    fail "locked toolchain requires OGI_GCC_SOURCE_COMMIT"
  [ "$observed_sysroot_identity" != MISSING ] ||
    fail "locked toolchain requires OGI_SYSROOT_ID"
  [ "$gcc_source_root" != MISSING ] ||
    fail "locked toolchain requires OGI_GCC_SOURCE_ROOT"
  [ "$expected_toolchain_root" != MISSING ] ||
    fail "locked toolchain requires OGI_TOOLCHAIN_ROOT"
  [ "$sysroot_root" != MISSING ] ||
    fail "locked toolchain requires OGI_SYSROOT_ROOT"
  [ "$release_cxx" != MISSING ] ||
    fail "locked toolchain requires OGI_RELEASE_CXX"
fi
if [ "$expected_toolchain_root" != MISSING ]; then
  expected_toolchain_root=$(canonical_path "$expected_toolchain_root")
  [ -d "$expected_toolchain_root" ] ||
    fail "OGI_TOOLCHAIN_ROOT is not a directory"
fi
if [ "$sysroot_root" != MISSING ]; then
  sysroot_root=$(canonical_path "$sysroot_root")
  [ -d "$sysroot_root" ] || fail "OGI_SYSROOT_ROOT is not a directory"
fi
if [ "$release_cxx" != MISSING ]; then
  release_cxx=$(canonical_path "$release_cxx")
  [ -x "$release_cxx" ] || fail "OGI_RELEASE_CXX is not executable"
fi
if [ "$lock_bundle_sha" != MISSING ] &&
   [ "$gcc_artifact_sha" != "$lock_bundle_sha" ]; then
  fail "provisioned GCC artifact does not match the selected toolchain lock"
fi
if [ "$lock_sysroot_sha" != MISSING ] &&
   [ "$sysroot_artifact_sha" != "$lock_sysroot_sha" ]; then
  fail "provisioned sysroot artifact does not match the selected toolchain lock"
fi
if [ "$lock_runner_digest" != MISSING ] &&
   [ "$observed_runner_digest" != "$lock_runner_digest" ]; then
  fail "runner image digest does not match the selected toolchain lock"
fi
if [ "$lock_source_commit" != MISSING ] &&
   [ "$observed_source_commit" != "$lock_source_commit" ]; then
  fail "observed GCC source commit does not match the selected toolchain lock"
fi
if [ "$lock_sysroot_identity" != MISSING ] &&
   [ "$observed_sysroot_identity" != "$lock_sysroot_identity" ]; then
  fail "observed sysroot identity does not match the selected toolchain lock"
fi

gcc_source_head=MISSING
gcc_source_tree=MISSING
if [ "$gcc_source_root" != MISSING ]; then
  gcc_source_root=$(canonical_path "$gcc_source_root")
  [ -d "$gcc_source_root/.git" ] || fail "OGI_GCC_SOURCE_ROOT is not a Git checkout"
  gcc_source_head=$("$git_command" -C "$gcc_source_root" rev-parse HEAD)
  [ "$gcc_source_head" = "$observed_source_commit" ] ||
    fail "GCC source checkout HEAD does not match OGI_GCC_SOURCE_COMMIT"
  [ -z "$("$git_command" -C "$gcc_source_root" status --porcelain=v1 --untracked-files=all)" ] ||
    fail "GCC source checkout is dirty"
  gcc_source_tree=$("$git_command" -C "$gcc_source_root" rev-parse 'HEAD^{tree}')
fi

source_mode=
source_archive=MISSING
source_archive_sha=MISSING
archive_commit_verified=not-applicable
archive_tree_verified=not-applicable
git_head=
git_tree=
source_date_epoch=${SOURCE_DATE_EPOCH:-}
if checkout_root=$("$git_command" -C "$root" rev-parse --show-toplevel 2>/dev/null) &&
   [ "$(canonical_path "$checkout_root")" = "$root" ]; then
  source_mode=git-checkout
  git_head=$("$git_command" -C "$root" rev-parse HEAD)
  git_tree=$("$git_command" -C "$root" rev-parse 'HEAD^{tree}')
  git_status=$("$git_command" -C "$root" status --porcelain=v1 --untracked-files=all)
  [ -z "$git_status" ] || fail "native qualification requires a clean checkout"
  source_date_epoch=$("$git_command" -C "$root" show -s --format=%ct "$git_head")
  write_source_tree "$root" "$source_tree_before"
  {
    printf 'mode\tgit-checkout\n'
    printf 'git_head\t%s\n' "$git_head"
    printf 'git_tree\t%s\n' "$git_tree"
    printf 'source_tree_sha256\t%s\n' "$(sha256_file "$source_tree_before")"
  } >"$source_identity_log"
else
  source_mode=source-archive
  [ ! -e "$root/.git" ] || fail "archive source root unexpectedly contains .git"
  [ ! -e "$root/build" ] ||
    fail "archive source root must not contain a pre-existing build directory"
  [ -n "${OGI_SOURCE_ARCHIVE_PATH:-}" ] ||
    fail "archive mode requires OGI_SOURCE_ARCHIVE_PATH"
  [ -n "${OGI_SOURCE_ARCHIVE_SHA256:-}" ] ||
    fail "archive mode requires OGI_SOURCE_ARCHIVE_SHA256"
  [ -n "${OGI_EXPECTED_GIT_HEAD:-}" ] ||
    fail "archive mode requires OGI_EXPECTED_GIT_HEAD"
  [ -n "${OGI_EXPECTED_GIT_TREE:-}" ] ||
    fail "archive mode requires OGI_EXPECTED_GIT_TREE"
  [ -n "$source_date_epoch" ] || fail "archive mode requires SOURCE_DATE_EPOCH"
  source_archive=$(canonical_path "$OGI_SOURCE_ARCHIVE_PATH")
  [ -f "$source_archive" ] || fail "source archive is unavailable: $source_archive"
  source_archive_sha=$(sha256_file "$source_archive")
  expected_source_sha=$(printf '%s' "$OGI_SOURCE_ARCHIVE_SHA256" | tr 'A-F' 'a-f')
  [ "$source_archive_sha" = "$expected_source_sha" ] ||
    fail "source archive SHA-256 does not match OGI_SOURCE_ARCHIVE_SHA256"
  for source_object in "$OGI_EXPECTED_GIT_HEAD" "$OGI_EXPECTED_GIT_TREE"; do
    printf '%s\n' "$source_object" | awk '
      !/^[0-9a-fA-F]+$/ || (length != 40 && length != 64) { exit 1 }
    ' || fail "archive Git identities must be full 40- or 64-hex object IDs"
  done
  case "$source_date_epoch" in
    ''|*[!0-9]*) fail "SOURCE_DATE_EPOCH must be an integer" ;;
  esac
  git_head=$OGI_EXPECTED_GIT_HEAD
  git_tree=$OGI_EXPECTED_GIT_TREE
  embedded_archive_head=$("$git_command" get-tar-commit-id <"$source_archive") ||
    fail "source archive lacks a readable Git archive commit identity"
  [ "$embedded_archive_head" = "$git_head" ] ||
    fail "source archive embedded commit differs from OGI_EXPECTED_GIT_HEAD"

  archive_reference_dir=$(mktemp -d "${TMPDIR:-/tmp}/libogi-native-source.XXXXXXXX")
  archive_members=$archive_reference_dir/members.txt
  "$archive_tool" -tf "$source_archive" >"$archive_members"
  archive_prefix=$(sed -n '1{s,/.*,,;p;}' "$archive_members")
  [ -n "$archive_prefix" ] || fail "source archive is empty"
  [ "$archive_prefix" = "$(basename "$root")" ] ||
    fail "source archive prefix does not match the extraction root"
  awk -v prefix="$archive_prefix" '
    $0 ~ /^\// || $0 ~ /\/\// || $0 ~ /(^|\/)\.($|\/)/ ||
        $0 ~ /(^|\/)\.\.($|\/)/ {
      print "unsafe archive member: " $0 > "/dev/stderr"; bad = 1
    }
    $0 != prefix "/" && index($0, prefix "/") != 1 {
      print "archive member escaped the single prefix: " $0 > "/dev/stderr"; bad = 1
    }
    seen[$0]++ {
      print "source archive repeats member: " $0 > "/dev/stderr"; bad = 1
    }
    { count++ }
    END { if (count == 0) bad = 1; exit bad }
  ' "$archive_members" || fail "source archive member topology is unsafe"
  archive_extract=$archive_reference_dir/extract
  mkdir -p "$archive_extract"
  "$archive_tool" -xf "$source_archive" -C "$archive_extract"
  archive_reference_root=$archive_extract/$archive_prefix
  [ -f "$archive_reference_root/CMakeLists.txt" ] ||
    fail "source archive reference extraction is incomplete"
  set -- "$git_command" -C "$archive_reference_root" init -q
  if [ "${#git_tree}" -eq 64 ]; then
    set -- "$@" --object-format=sha256
  fi
  GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null "$@"
  GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null \
    "$git_command" -C "$archive_reference_root" -c core.autocrlf=false \
    add -f -- .
  reconstructed_archive_tree=$(GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null \
    "$git_command" -C "$archive_reference_root" write-tree)
  [ "$reconstructed_archive_tree" = "$git_tree" ] ||
    fail "source archive content does not reconstruct OGI_EXPECTED_GIT_TREE"
  archive_commit_verified=yes
  archive_tree_verified=yes
  reference_manifest=$archive_reference_dir/reference-tree.tsv
  write_source_tree "$archive_reference_root" "$reference_manifest"
  write_source_tree "$root" "$source_tree_before"
  cmp -s "$reference_manifest" "$source_tree_before" ||
    fail "source root is not an exact extraction of the supplied archive"
  {
    printf 'mode\tsource-archive\n'
    printf 'source_archive_sha256\t%s\n' "$source_archive_sha"
    printf 'archive_prefix\t%s\n' "$archive_prefix"
    printf 'git_head\t%s\n' "$git_head"
    printf 'git_tree\t%s\n' "$git_tree"
    printf 'archive_commit_verified\tyes\n'
    printf 'archive_tree_verified\tyes\n'
    printf 'source_tree_sha256\t%s\n' "$(sha256_file "$source_tree_before")"
  } >"$source_identity_log"
fi

cd "$root"
build_dir=$root/build/$preset
[ ! -e "$build_dir" ] ||
  fail "native qualification requires an absent build directory: $build_dir"
configure_log=$results/configure.log
build_log=$results/build.log
benchmark_log=$results/benchmark-build.log
toolchain_log=$results/toolchain-lock.log
toolchain_tree_before=$results/toolchain-tree.before.tsv
toolchain_tree_after=$results/toolchain-tree.after.tsv
toolchain_artifact_tree=$results/toolchain-artifact-tree.tsv
sysroot_tree_before=$results/sysroot-tree.before.tsv
sysroot_tree_after=$results/sysroot-tree.after.tsv
sysroot_artifact_tree=$results/sysroot-artifact-tree.tsv
inventory=$results/test-inventory.txt
test_names=$results/test-names.txt
ctest_log=$results/ctest.log
junit=$results/ctest.junit.xml
cache_copy=$results/CMakeCache.txt
provenance=$results/provenance.tsv
result=$results/result.tsv
artifact_manifest=$results/artifacts.sha256

lane_stage=configure
set -- "$cmake_command" --fresh --preset "$preset" \
  "-DOGI_RELEASE_GIT=$git_command"
if [ "$host_os" = Linux ] && [ "$expected_toolchain_root" != MISSING ]; then
  set -- "$@" "-DOGI_GCC_TRUNK_PREFIX=$expected_toolchain_root"
fi
run_logged configure "$configure_log" "$@"

cache=$build_dir/CMakeCache.txt
[ -f "$cache" ] || fail "configured CMake cache is missing: $cache"
compiler=$(canonical_path "$(cache_value "$cache" CMAKE_CXX_COMPILER)")
cc=$(canonical_path "$(cache_value "$cache" CMAKE_C_COMPILER)")
[ -x "$compiler" ] || fail "configured compiler is not executable: $compiler"
[ -x "$cc" ] || fail "configured C compiler is not executable: $cc"
compiler_sha=$(sha256_file "$compiler")
cc_sha=$(sha256_file "$cc")
match_locked_digest "$compiler_sha" "$lock_cxx_sha" compiler
match_locked_digest "$cc_sha" "$lock_cc_sha" C-compiler
if [ "$release_cxx" != MISSING ]; then
  [ "$compiler" = "$release_cxx" ] ||
    fail "configured compiler does not equal OGI_RELEASE_CXX"
fi

toolchain_bin=$(canonical_path "$(dirname "$compiler")")
[ "$(basename "$toolchain_bin")" = bin ] ||
  fail "configured compiler is not in a canonical toolchain bin directory"
toolchain_root=$(canonical_path "$toolchain_bin/..")
case "$compiler" in
  "$toolchain_root"/bin/*) ;;
  *) fail "configured compiler escaped the derived toolchain root" ;;
esac
if [ "$expected_toolchain_root" != MISSING ]; then
  [ "$toolchain_root" = "$expected_toolchain_root" ] ||
    fail "configured compiler prefix does not equal OGI_TOOLCHAIN_ROOT"
fi
lane_stage=toolchain-tree-before
write_toolchain_tree "$toolchain_root" "$toolchain_tree_before"
toolchain_tree_sha=$(sha256_file "$toolchain_tree_before")
toolchain_file_count=$(awk -F '\t' '$1 == "F" { count++ } END { print count + 0 }' \
  "$toolchain_tree_before")
toolchain_symlink_count=$(awk -F '\t' '$1 == "L" { count++ } END { print count + 0 }' \
  "$toolchain_tree_before")
toolchain_installed_bytes=$(find "$toolchain_root" -type f -print |
  while IFS= read -r installed_file; do
    stat_size "$installed_file"
  done | awk '{ total += $1 } END { printf "%.0f\n", total + 0 }')
match_locked_digest "$toolchain_tree_sha" "$lock_tree_sha" installed-toolchain-tree
if [ "$lock_file_count" != MISSING ] &&
   [ "$toolchain_file_count" != "$lock_file_count" ]; then
  fail "installed toolchain file count does not match the selected lock"
fi
if [ "$lock_symlink_count" != MISSING ] &&
   [ "$toolchain_symlink_count" != "$lock_symlink_count" ]; then
  fail "installed toolchain symlink count does not match the selected lock"
fi
if [ "$lock_status" = locked ] &&
   [ "$toolchain_installed_bytes" != "$lock_installed_bytes" ]; then
  fail "installed toolchain byte count does not match the selected lock"
fi

: >"$toolchain_artifact_tree"
if [ "$gcc_artifact" != MISSING ]; then
  gcc_reference_dir=$(mktemp -d "${TMPDIR:-/tmp}/libogi-native-gcc.XXXXXXXX")
  lane_stage=toolchain-artifact-binding
  extract_single_prefix_manifest "$gcc_artifact" "$toolchain_artifact_tree" \
    "$gcc_reference_dir" "GCC bundle"
  cmp -s "$toolchain_artifact_tree" "$toolchain_tree_before" ||
    fail "configured toolchain tree is not the exact GCC bundle content"
elif [ "$lock_status" = locked ]; then
  fail "locked toolchain lacks its GCC bundle"
fi

compiler_sysroot_raw=$("$compiler" -print-sysroot)
if [ -n "$compiler_sysroot_raw" ]; then
  compiler_sysroot=$(canonical_path "$compiler_sysroot_raw")
else
  compiler_sysroot='<host-root>'
fi
: >"$sysroot_tree_before"
: >"$sysroot_artifact_tree"
if [ "$sysroot_artifact" != MISSING ]; then
  [ "$sysroot_root" != MISSING ] ||
    fail "OGI_SYSROOT_ARTIFACT_PATH requires OGI_SYSROOT_ROOT"
  [ "$sysroot_root" != / ] ||
    fail "a locked sysroot must use a dedicated immutable root, not /"
  [ "$compiler_sysroot" = "$sysroot_root" ] ||
    fail "compiler -print-sysroot does not equal OGI_SYSROOT_ROOT"
  lane_stage=sysroot-tree-before
  write_toolchain_tree "$sysroot_root" "$sysroot_tree_before"
  sysroot_reference_dir=$(mktemp -d "${TMPDIR:-/tmp}/libogi-native-sysroot.XXXXXXXX")
  lane_stage=sysroot-artifact-binding
  extract_single_prefix_manifest "$sysroot_artifact" "$sysroot_artifact_tree" \
    "$sysroot_reference_dir" "sysroot"
  cmp -s "$sysroot_artifact_tree" "$sysroot_tree_before" ||
    fail "compiler sysroot tree is not the exact sysroot artifact content"
elif [ "$lock_status" = locked ]; then
  fail "locked toolchain lacks its sysroot artifact"
fi

selected_ld=$(compiler_program "$compiler" ld)
selected_ar=$(compiler_program "$compiler" ar)
selected_ranlib=$(compiler_program "$compiler" ranlib)
selected_nm=$(compiler_program "$compiler" nm)
selected_readelf=$(compiler_program "$compiler" readelf)
selected_strip=$(compiler_program "$compiler" strip)
match_locked_digest "$(sha256_file "$selected_ld")" "$lock_ld_sha" linker
match_locked_digest "$(sha256_file "$selected_ar")" "$lock_ar_sha" archiver
match_locked_digest "$(sha256_file "$selected_ranlib")" "$lock_ranlib_sha" ranlib
match_locked_digest "$(sha256_file "$selected_nm")" "$lock_nm_sha" nm
match_locked_digest "$(sha256_file "$selected_readelf")" "$lock_readelf_sha" readelf
match_locked_digest "$(sha256_file "$selected_strip")" "$lock_strip_sha" strip

cmake_path=$cmake_command
git_path=$git_command
match_locked_digest "$(sha256_file "$cmake_path")" "$lock_cmake_sha" CMake
match_locked_digest "$(sha256_file "$git_path")" "$lock_git_sha" Git
match_locked_digest "$(sha256_file "$archive_tool")" "$lock_archive_sha" archive-tool

target_triple=$(cache_value "$cache" OGI_TARGET_TRIPLE)
if [ "$lock_target" != MISSING ] && [ "$target_triple" != "$lock_target" ]; then
  fail "configured target triple does not match the selected toolchain lock"
fi

set -- "$cmake_command"
if [ "$lock_status" = locked ]; then
  set -- "$@" -DREQUIRE_LOCKED=ON -DVERIFY_OBSERVED=ON
else
  set -- "$@" -DREQUIRE_LOCKED=OFF -DVERIFY_OBSERVED=OFF
fi
set -- "$@" "-DLOCK_FILE=$toolchain_lock" "-DSOURCE_ROOT=$root" \
  "-DTOOLCHAIN_ID=$toolchain_id"
if [ "$lock_status" != unavailable ]; then
  set -- "$@" "-DCXX=$compiler" "-DCC=$cc" "-DLD=$selected_ld" \
    "-DAR=$selected_ar" "-DRANLIB=$selected_ranlib" "-DNM=$selected_nm" \
    "-DREADELF=$selected_readelf" "-DSTRIP=$selected_strip" \
    "-DGIT=$git_path" "-DARCHIVE_TOOL=$archive_tool"
fi
if [ "$gcc_artifact_sha" != MISSING ]; then
  set -- "$@" "-DOBSERVED_COMPILER_BUNDLE_SHA256=$gcc_artifact_sha"
fi
if [ "$sysroot_artifact_sha" != MISSING ]; then
  set -- "$@" "-DOBSERVED_SYSROOT_SHA256=$sysroot_artifact_sha"
fi
if [ "$observed_runner_digest" != MISSING ]; then
  set -- "$@" "-DOBSERVED_RUNNER_IMAGE_DIGEST=$observed_runner_digest"
fi
if [ "$observed_source_commit" != MISSING ]; then
  set -- "$@" "-DOBSERVED_GCC_SOURCE_COMMIT=$observed_source_commit"
fi
if [ "$observed_sysroot_identity" != MISSING ]; then
  set -- "$@" "-DOBSERVED_SYSROOT_IDENTITY=$observed_sysroot_identity"
fi
if [ "$gcc_source_root" != MISSING ]; then
  set -- "$@" "-DGCC_SOURCE_ROOT=$gcc_source_root"
fi
set -- "$@" -P "$toolchain_validator"
lane_stage=toolchain-lock
run_logged toolchain-lock "$toolchain_log" "$@"

lane_stage=build
run_logged build "$build_log" "$cmake_command" --build --preset "$preset" --parallel "$jobs"

benchmark_count=0
if [ "$benchmark_mode" = all ]; then
  set -- "$cmake_command" --build --preset "$preset" --parallel "$jobs" --target
  while IFS= read -r benchmark_target; do
    case "$benchmark_target" in
      ''|'#'*) continue ;;
    esac
    set -- "$@" "$benchmark_target"
    benchmark_count=$((benchmark_count + 1))
  done <"$benchmark_manifest"
  lane_stage=benchmark-build
  run_logged benchmark-build "$benchmark_log" "$@"
else
  printf 'benchmark targets are not part of the %s strict-only profile\n' \
    "$preset" >"$benchmark_log"
fi

cache=$build_dir/CMakeCache.txt
[ -f "$cache" ] || fail "configured CMake cache is missing: $cache"
[ "$(cache_value "$cache" CMAKE_BUILD_TYPE)" = "$build_type" ] ||
  fail "configured build type does not match native-matrix.tsv"
[ "$(cache_value "$cache" OGI_LINUX_LIBC)" = "$expected_libc" ] ||
  fail "configured libc does not match native-matrix.tsv"
[ "$(cache_value "$cache" OGI_SANITIZER)" = "$sanitizer" ] ||
  fail "requested sanitizer does not match native-matrix.tsv"
[ "$(cache_value "$cache" OGI_SANITIZER_EFFECTIVE)" = "$sanitizer" ] ||
  fail "effective sanitizer does not match native-matrix.tsv"
[ "$(cache_value "$cache" OGI_STRICT_RUNTIME)" = "$strict" ] ||
  fail "configured strict profile does not match native-matrix.tsv"
[ "$(cache_value "$cache" BUILD_TESTING)" = ON ] ||
  fail "native qualification requires BUILD_TESTING=ON"
[ "$(cache_value "$cache" OGI_ENABLE_STDLIB_BASELINES)" = OFF ] ||
  fail "hosted stdlib benchmark baselines must remain opt-in and outside native qualification"
if [ "$sanitizer" = none ] &&
   [ -n "$(cache_value "$cache" CMAKE_BUILD_RPATH)" ]; then
  fail "unsanitized native evidence binaries must not carry a configured build RPATH"
fi

configured_compiler=$(canonical_path "$(cache_value "$cache" CMAKE_CXX_COMPILER)")
[ "$configured_compiler" = "$compiler" ] ||
  fail "configured compiler changed during the build"
configured_cc=$(canonical_path "$(cache_value "$cache" CMAKE_C_COMPILER)")
[ "$configured_cc" = "$cc" ] || fail "configured C compiler changed during the build"
for configured_tool_pair in \
    "CMAKE_LINKER:$selected_ld" \
    "CMAKE_NM:$selected_nm" \
    "CMAKE_READELF:$selected_readelf" \
    "CMAKE_STRIP:$selected_strip"; do
  configured_tool_key=${configured_tool_pair%%:*}
  expected_tool_path=${configured_tool_pair#*:}
  configured_tool_path=$(canonical_path "$(cache_value "$cache" "$configured_tool_key")")
  [ "$configured_tool_path" = "$expected_tool_path" ] ||
    fail "$configured_tool_key is not the tool selected by the configured compiler"
done
for wrapper_key in CMAKE_AR CMAKE_RANLIB; do
  wrapper_path=$(canonical_path "$(cache_value "$cache" "$wrapper_key")")
  case "$wrapper_path" in
    "$toolchain_root"/bin/*) ;;
    *) fail "$wrapper_key is outside the locked compiler installation tree" ;;
  esac
done
compiler_version=$("$compiler" --version 2>&1 | sed -n '1p')
target_triple=$(cache_value "$cache" OGI_TARGET_TRIPLE)
case "$target_triple" in
  x86_64-*) ;;
  *) fail "native matrix currently qualifies only x86-64, got $target_triple" ;;
esac

cmake_version=$("$cmake_command" --version | sed -n '1s/^cmake version //p')
if [ "$lock_cmake_version" != MISSING ] &&
   [ "$cmake_version" != "$lock_cmake_version" ]; then
  fail "CMake version does not match the selected toolchain lock"
fi
if [ "$host_os" = Linux ]; then
  libc_version=$(ldd --version 2>&1 | sed -n '1,2p' | tr '\n' ';')
else
  libc_version=$(freebsd-version -ku 2>&1 | tr '\n' ';')
fi

toolchain_file=$(canonical_path "$(cache_value "$cache" CMAKE_TOOLCHAIN_FILE)")
[ -f "$toolchain_file" ] || fail "configured toolchain file is missing"
cp "$cache" "$cache_copy"

: >"$provenance"
record schema 1
record preset "$preset"
record runner_label "$runner_label"
record host_os "$host_os"
record host_uname "$(uname -a)"
record libc "$expected_libc"
record libc_version "$libc_version"
record build_type "$build_type"
record sanitizer "$sanitizer"
record strict "$strict"
record evidence_status "$evidence_status"
record source_mode "$source_mode"
record git_head "$git_head"
record git_tree "$git_tree"
if [ "$source_mode" = git-checkout ]; then
  record git_status clean
else
  record git_status archive-exact
fi
record source_date_epoch "$source_date_epoch"
record source_archive_path "$source_archive"
record source_archive_sha256 "$source_archive_sha"
record archive_commit_verified "$archive_commit_verified"
record archive_tree_verified "$archive_tree_verified"
record source_tree_sha256 "$(sha256_file "$source_tree_before")"
record native_matrix_sha256 "$(sha256_file "$matrix")"
record benchmark_manifest_sha256 "$(sha256_file "$benchmark_manifest")"
record cmake_presets_sha256 "$(sha256_file "$root/CMakePresets.json")"
record runner_sha256 "$(sha256_file "$root/cmake/run-native-lane.sh")"
record validator_sha256 "$(sha256_file "$validator")"
record toolchain_id "$toolchain_id"
record toolchain_lock_status "$lock_status"
record toolchain_lock_sha256 "$(sha256_file "$toolchain_lock")"
record locked_gcc_source_commit "$lock_source_commit"
record locked_gcc_source_status "$lock_source_status"
record gcc_source_root "$gcc_source_root"
record gcc_source_commit "$observed_source_commit"
record gcc_source_tree "$gcc_source_tree"
if [ "$gcc_source_root" != MISSING ]; then
  record gcc_source_status verified-clean
else
  record gcc_source_status unavailable
fi
record gcc_artifact_path "$gcc_artifact"
record gcc_artifact_sha256 "$gcc_artifact_sha"
if [ "$lock_bundle_sha" != MISSING ] &&
   [ "$gcc_artifact_sha" = "$lock_bundle_sha" ]; then
  record gcc_artifact_verified yes
else
  record gcc_artifact_verified no
fi
record toolchain_root "$toolchain_root"
record installed_tree_sha256 "$toolchain_tree_sha"
record installed_file_count "$toolchain_file_count"
record installed_symlink_count "$toolchain_symlink_count"
record installed_bytes "$toolchain_installed_bytes"
record toolchain_artifact_tree_sha256 "$(sha256_file "$toolchain_artifact_tree")"
if [ "$gcc_artifact" != MISSING ]; then
  record toolchain_artifact_binding exact
else
  record toolchain_artifact_binding unavailable
fi
record compiler_path "$compiler"
record compiler_sha256 "$compiler_sha"
record cc_path "$cc"
record cc_sha256 "$cc_sha"
record compiler_version "$compiler_version"
record target_triple "$target_triple"
record compiler_sysroot "$compiler_sysroot"
record locked_sysroot_identity "$lock_sysroot_identity"
record sysroot_identity "$observed_sysroot_identity"
record sysroot_root "$sysroot_root"
record sysroot_artifact_path "$sysroot_artifact"
record sysroot_sha256 "$sysroot_artifact_sha"
record sysroot_tree_sha256 "$(sha256_file "$sysroot_tree_before")"
record sysroot_artifact_tree_sha256 "$(sha256_file "$sysroot_artifact_tree")"
if [ "$sysroot_artifact" != MISSING ]; then
  record sysroot_artifact_binding exact
else
  record sysroot_artifact_binding unavailable
fi
record runner_image_digest "$observed_runner_digest"
record cmake_path "$cmake_path"
record cmake_sha256 "$(sha256_file "$cmake_path")"
record git_path "$git_path"
record git_sha256 "$(sha256_file "$git_path")"
record archive_tool_path "$archive_tool"
record archive_tool_sha256 "$(sha256_file "$archive_tool")"
record cmake_version "$cmake_version"
record cmake_cache_sha256 "$(sha256_file "$cache_copy")"
record toolchain_file "$toolchain_file"
record toolchain_file_sha256 "$(sha256_file "$toolchain_file")"
record cxx_flags "$(cache_value "$cache" CMAKE_CXX_FLAGS)"
profile_suffix=$(printf '%s' "$build_type" | tr 'a-z' 'A-Z')
record cxx_profile_flags "$(cache_value "$cache" CMAKE_CXX_FLAGS_$profile_suffix)"
record exe_linker_flags "$(cache_value "$cache" CMAKE_EXE_LINKER_FLAGS)"
record build_rpath "$(cache_value "$cache" CMAKE_BUILD_RPATH)"
record jobs "$jobs"
record_tool selected_ld "$selected_ld"
record_tool selected_ar "$selected_ar"
record_tool selected_ranlib "$selected_ranlib"
record_tool selected_nm "$selected_nm"
record_tool selected_readelf "$selected_readelf"
record_tool selected_strip "$selected_strip"
for tool_spec in \
    "ar:$(cache_value "$cache" CMAKE_AR)" \
    "ranlib:$(cache_value "$cache" CMAKE_RANLIB)" \
    "linker:$(cache_value "$cache" CMAKE_LINKER)" \
    "nm:$(cache_value "$cache" CMAKE_NM)" \
    "readelf:$(cache_value "$cache" CMAKE_READELF)" \
    "strip:$(cache_value "$cache" CMAKE_STRIP)"; do
  tool_key=${tool_spec%%:*}
  tool_path=${tool_spec#*:}
  record_tool "$tool_key" "$tool_path"
done

lane_stage=test-inventory
"$ctest_command" --test-dir "$build_dir" -N >"$inventory" 2>&1
cat "$inventory"
if grep -Eq 'Could not find executable|Test not available without configuration' "$inventory"; then
  fail "CTest inventory contains an unavailable executable"
fi
sed -n 's/^ *Test *#[0-9][0-9]*: //p' "$inventory" >"$test_names"
listed_tests=$(awk 'NF { count++ } END { print count + 0 }' "$test_names")
reported_tests=$(sed -n 's/^Total Tests: //p' "$inventory" | sed -n '1p')
[ "$listed_tests" = "$reported_tests" ] ||
  fail "CTest name inventory and reported total differ"
case "$expected_tests" in
  pending) ;;
  *[!0-9]*|'') fail "invalid expected test count in native-matrix.tsv" ;;
  *)
    [ "$listed_tests" = "$expected_tests" ] ||
      fail "$preset lists $listed_tests tests, expected $expected_tests"
    ;;
esac

lane_stage=ctest
if "$ctest_command" --preset "$preset" --no-tests=error --output-on-failure \
    --output-junit "$junit" >"$ctest_log" 2>&1; then
  cat "$ctest_log"
else
  ctest_status=$?
  cat "$ctest_log" >&2
  exit "$ctest_status"
fi

executed_tests=$(xml_attribute "$junit" tests)
failures=$(xml_attribute "$junit" failures)
disabled=$(xml_attribute "$junit" disabled)
skipped=$(xml_attribute "$junit" skipped)
[ "$executed_tests" = "$listed_tests" ] || fail "JUnit did not execute the exact listed inventory"
[ "$failures" = 0 ] || fail "JUnit reports $failures failures"
[ "$disabled" = 0 ] || fail "JUnit reports $disabled disabled tests"
[ "$skipped" = 0 ] || fail "JUnit reports $skipped skipped tests"
grep -Fq "100% tests passed, 0 tests failed out of $listed_tests" "$ctest_log" ||
  fail "CTest transcript lacks the exact all-pass summary"
if grep -Eq 'Not Run|\*\*\*Not Run|The following tests did not run' "$ctest_log"; then
  fail "CTest transcript contains a non-run test"
fi

lane_stage=final-provenance
write_source_tree "$root" "$source_tree_after"
cmp -s "$source_tree_before" "$source_tree_after" ||
  fail "source content changed during native qualification"
if [ "$source_mode" = git-checkout ]; then
  [ "$("$git_command" -C "$root" rev-parse HEAD)" = "$git_head" ] ||
    fail "source HEAD changed during native qualification"
  [ "$("$git_command" -C "$root" rev-parse 'HEAD^{tree}')" = "$git_tree" ] ||
    fail "source tree object changed during native qualification"
  [ -z "$("$git_command" -C "$root" status --porcelain=v1 --untracked-files=all)" ] ||
    fail "source checkout became dirty during native qualification"
else
  [ "$(sha256_file "$source_archive")" = "$source_archive_sha" ] ||
    fail "source archive changed during native qualification"
fi
if [ "$gcc_source_root" != MISSING ]; then
  [ "$("$git_command" -C "$gcc_source_root" rev-parse HEAD)" = "$gcc_source_head" ] ||
    fail "GCC source HEAD changed during native qualification"
  [ "$("$git_command" -C "$gcc_source_root" rev-parse 'HEAD^{tree}')" = "$gcc_source_tree" ] ||
    fail "GCC source tree changed during native qualification"
  [ -z "$("$git_command" -C "$gcc_source_root" status --porcelain=v1 --untracked-files=all)" ] ||
    fail "GCC source checkout became dirty during native qualification"
fi
write_toolchain_tree "$toolchain_root" "$toolchain_tree_after"
cmp -s "$toolchain_tree_before" "$toolchain_tree_after" ||
  fail "installed toolchain tree changed during native qualification"
if [ "$sysroot_root" != MISSING ]; then
  write_toolchain_tree "$sysroot_root" "$sysroot_tree_after"
  cmp -s "$sysroot_tree_before" "$sysroot_tree_after" ||
    fail "compiler sysroot tree changed during native qualification"
else
  : >"$sysroot_tree_after"
fi
for final_tool_key in compiler cc cmake git archive_tool selected_ld \
    selected_ar selected_ranlib selected_nm selected_readelf selected_strip \
    ar ranlib linker nm readelf strip; do
  final_tool_path=$(awk -F '\t' -v key="${final_tool_key}_path" \
    '$1 == key { print $2 }' "$provenance")
  final_tool_sha=$(awk -F '\t' -v key="${final_tool_key}_sha256" \
    '$1 == key { print $2 }' "$provenance")
  [ -x "$final_tool_path" ] || fail "$final_tool_key disappeared during qualification"
  [ "$(sha256_file "$final_tool_path")" = "$final_tool_sha" ] ||
    fail "$final_tool_key changed during native qualification"
done
if [ "$gcc_artifact" != MISSING ]; then
  [ "$(sha256_file "$gcc_artifact")" = "$gcc_artifact_sha" ] ||
    fail "GCC artifact changed during native qualification"
fi
if [ "$sysroot_artifact" != MISSING ]; then
  [ "$(sha256_file "$sysroot_artifact")" = "$sysroot_artifact_sha" ] ||
    fail "sysroot artifact changed during native qualification"
fi
[ "$(sha256_file "$cache")" = "$(sha256_file "$cache_copy")" ] ||
  fail "CMake cache changed after provenance capture"
[ "$(sha256_file "$toolchain_file")" = "$(awk -F '\t' '$1 == "toolchain_file_sha256" {print $2}' "$provenance")" ] ||
  fail "toolchain file changed during native qualification"
[ "$(sha256_file "$toolchain_lock")" = "$(awk -F '\t' '$1 == "toolchain_lock_sha256" {print $2}' "$provenance")" ] ||
  fail "toolchain lock changed during native qualification"

: >"$artifact_manifest"
for artifact_name in configure.log build.log benchmark-build.log \
    toolchain-lock.log toolchain-tree.before.tsv toolchain-tree.after.tsv \
    toolchain-artifact-tree.tsv sysroot-tree.before.tsv sysroot-tree.after.tsv \
    sysroot-artifact-tree.tsv source-identity.log source-tree.before.tsv \
    source-tree.after.tsv test-inventory.txt test-names.txt ctest.log \
    ctest.junit.xml CMakeCache.txt provenance.tsv; do
  printf '%s  %s\n' "$(sha256_file "$results/$artifact_name")" "$artifact_name" \
    >>"$artifact_manifest"
done

: >"$result"
printf 'schema\t1\n' >>"$result"
printf 'preset\t%s\n' "$preset" >>"$result"
printf 'host_os\t%s\n' "$host_os" >>"$result"
printf 'libc\t%s\n' "$expected_libc" >>"$result"
printf 'build_type\t%s\n' "$build_type" >>"$result"
printf 'sanitizer\t%s\n' "$sanitizer" >>"$result"
printf 'strict\t%s\n' "$strict" >>"$result"
printf 'evidence_status\t%s\n' "$evidence_status" >>"$result"
printf 'toolchain_id\t%s\n' "$toolchain_id" >>"$result"
printf 'toolchain_lock_status\t%s\n' "$lock_status" >>"$result"
printf 'source_mode\t%s\n' "$source_mode" >>"$result"
printf 'installed_tree_sha256\t%s\n' "$toolchain_tree_sha" >>"$result"
printf 'expected_tests\t%s\n' "$expected_tests" >>"$result"
printf 'listed_tests\t%s\n' "$listed_tests" >>"$result"
printf 'executed_tests\t%s\n' "$executed_tests" >>"$result"
printf 'failures\t%s\n' "$failures" >>"$result"
printf 'disabled\t%s\n' "$disabled" >>"$result"
printf 'skipped\t%s\n' "$skipped" >>"$result"
printf 'benchmark_targets\t%s\n' "$benchmark_count" >>"$result"
printf 'artifact_manifest_sha256\t%s\n' "$(sha256_file "$artifact_manifest")" >>"$result"

lane_stage=result-validation
"$validator" --candidate-result "$results" "$root"
if [ "$evidence_status" = inventory-locked ] && [ "$lock_status" = locked ]; then
  published_status=pass
else
  published_status=pass-unclaimed
fi
mv "$result" "$staged_result"
result=$staged_result
printf 'status\t%s\n' "$published_status" >>"$result"
"$validator" --staged-result "$staged_result" "$results" "$root"
result=$results/result.tsv
mv "$staged_result" "$result"
lane_status=$published_status

finish_status=0
finish
trap - EXIT HUP INT TERM
printf 'PASS: %s completed with %s exact tests; status=%s; evidence=%s\n' \
  "$preset" "$listed_tests" "$lane_status" "$results"
