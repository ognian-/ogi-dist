#!/bin/sh
set -eu

LC_ALL=C
export LC_ALL

if [ "$#" -lt 3 ] || [ "$#" -gt 5 ]; then
  echo "usage: $0 BASELINE_TREE PLATFORM_CONFIG_INCLUDE OUTPUT [PAIRS] [CPU]" >&2
  exit 2
fi

baseline_argument=$1
platform_config_argument=$2
output_argument=$3
pairs=${4:-15}
cpu=${5:-0}
# Keep even the smallest backend-counter mode above the sub-millisecond noise
# floor.  The timer-heavy modes remain short enough for the paired native gate.
iterations=10000000
batch=64
expected_baseline=ef25422ab2d77df340cc900c189bf10c7265fbf2
expected_baseline_tree=ed02f2fa4b93753e89c022b03d4387cac837be6c

case $pairs in
  ''|*[!0-9]*) echo "PAIRS must be an integer" >&2; exit 2 ;;
esac
if [ "$pairs" -ne 15 ]; then
  echo "timer collection starts with exactly 15 pairs and extends unstable modes internally" >&2
  exit 2
fi
case $cpu in
  ''|*[!0-9]*) echo "CPU must be a nonnegative integer" >&2; exit 2 ;;
esac

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd -P)
baseline_root=$(CDPATH= cd -- "$baseline_argument" && pwd -P) || {
  echo "baseline tree does not exist" >&2
  exit 2
}
platform_config_include=$(CDPATH= cd -- "$platform_config_argument" &&
  pwd -P) || {
  echo "platform config include directory does not exist" >&2
  exit 2
}
analyzer=$script_dir/analyze_timer_metric_regression.awk
benchmark_source=$script_dir/bench_timer_metric_regression.cpp
runner_source=$script_dir/run_timer_metric_regression.sh
platform_config=$platform_config_include/ogi/config.hpp
if [ ! -f "$analyzer" ] || [ ! -f "$benchmark_source" ] ||
   [ ! -f "$platform_config" ]; then
  echo "timer benchmark source, analyzer, or platform config is missing" >&2
  exit 2
fi
if [ "$baseline_root" = "$repo_root" ]; then
  echo "baseline and candidate must be distinct Git worktrees" >&2
  exit 2
fi

candidate_head=$(git -C "$repo_root" rev-parse HEAD)
candidate_tree=$(git -C "$repo_root" rev-parse 'HEAD^{tree}')
candidate_status=$(git -C "$repo_root" status --porcelain=v1 \
  --untracked-files=all)
baseline_head=$(git -C "$baseline_root" rev-parse HEAD)
baseline_tree=$(git -C "$baseline_root" rev-parse 'HEAD^{tree}')
baseline_status=$(git -C "$baseline_root" status --porcelain=v1 \
  --untracked-files=all)
if [ "$baseline_head" != "$expected_baseline" ] ||
   [ "$baseline_tree" != "$expected_baseline_tree" ]; then
  echo "baseline worktree must be exact ef25422" >&2
  exit 2
fi
if [ -n "$candidate_status" ] || [ -n "$baseline_status" ]; then
  echo "qualifying timer runs require clean baseline and candidate worktrees" >&2
  exit 2
fi
candidate_status_sha=$(printf '%s' "$candidate_status" | sha256sum |
  awk '{print $1}')
baseline_status_sha=$(printf '%s' "$baseline_status" | sha256sum |
  awk '{print $1}')

for source_path in common/bench/bench_timer_metric_regression.cpp \
                   common/bench/analyze_timer_metric_regression.awk \
                   common/bench/run_timer_metric_regression.sh; do
  working_blob=$(git -C "$repo_root" hash-object "$source_path")
  head_blob=$(git -C "$repo_root" rev-parse "$candidate_head:$source_path")
  if [ "$working_blob" != "$head_blob" ]; then
    echo "timer gate source does not match candidate HEAD: $source_path" >&2
    exit 2
  fi
done

compiler_argument=${CXX:-g++-trunk}
compiler=$(command -v "$compiler_argument") || {
  echo "CXX must name one executable, not a command with arguments" >&2
  exit 2
}
compiler=$(readlink -f "$compiler")
if [ ! -x "$compiler" ]; then
  echo "compiler is not executable" >&2
  exit 2
fi
compiler_sha=$(sha256sum "$compiler" | awk '{print $1}')
compiler_version=$($compiler --version | sed -n '1p')
target_triple=$($compiler -dumpmachine)
compiler_sysroot=$($compiler -print-sysroot)
if [ -z "$compiler_sysroot" ]; then compiler_sysroot=native-default; fi
compiler_search_dirs=$($compiler -print-search-dirs)
compiler_search_dirs_sha=$(printf '%s\n' "$compiler_search_dirs" |
  sha256sum | awk '{print $1}')
linker_argument=$($compiler -print-prog-name=ld)
linker=$(command -v "$linker_argument") || {
  echo "compiler linker is not executable" >&2
  exit 2
}
linker=$(readlink -f "$linker")
linker_sha=$(sha256sum "$linker" | awk '{print $1}')
linker_version=$($linker --version | sed -n '1p')
startup_object=$($compiler -print-file-name=crt1.o)
compiler_libc=$($compiler -print-file-name=libc.so)
compiler_libgcc=$($compiler -print-libgcc-file-name)
if [ ! -f "$startup_object" ] || [ ! -f "$compiler_libc" ] ||
   [ ! -f "$compiler_libgcc" ]; then
  echo "compiler startup, libc, or libgcc artifact is unresolved" >&2
  exit 2
fi
startup_object=$(readlink -f "$startup_object")
compiler_libc=$(readlink -f "$compiler_libc")
compiler_libgcc=$(readlink -f "$compiler_libgcc")
startup_object_sha=$(sha256sum "$startup_object" | awk '{print $1}')
compiler_libc_sha=$(sha256sum "$compiler_libc" | awk '{print $1}')
compiler_libgcc_sha=$(sha256sum "$compiler_libgcc" | awk '{print $1}')
config_target=$(sed -n \
  's/^#define OGI_TARGET_TRIPLE "\([^"]*\)"/\1/p' "$platform_config" |
  sed -n '1p')
if [ -z "$config_target" ] || [ "$config_target" != "$target_triple" ]; then
  echo "platform config target does not match compiler target" >&2
  exit 2
fi

benchmark_sha=$(sha256sum "$benchmark_source" | awk '{print $1}')
analyzer_sha=$(sha256sum "$analyzer" | awk '{print $1}')
runner_sha=$(sha256sum "$runner_source" | awk '{print $1}')
platform_config_sha=$(sha256sum "$platform_config" | awk '{print $1}')
baseline_timer_blob=$(git -C "$baseline_root" rev-parse \
  "$baseline_head:common/include/ogi/coro/timer.hpp")
candidate_timer_blob=$(git -C "$repo_root" rev-parse \
  "$candidate_head:common/include/ogi/coro/timer.hpp")
baseline_common_tree=$(git -C "$baseline_root" rev-parse \
  "$baseline_head:common/include")
candidate_common_tree=$(git -C "$repo_root" rev-parse \
  "$candidate_head:common/include")
baseline_cppmagic_tree=$(git -C "$baseline_root" rev-parse \
  "$baseline_head:cppmagic/include")
candidate_cppmagic_tree=$(git -C "$repo_root" rev-parse \
  "$candidate_head:cppmagic/include")

case $output_argument in
  *.tsv) output_stem_argument=${output_argument%.tsv} ;;
  *) output_stem_argument=$output_argument ;;
esac
output_directory=$(CDPATH= cd -- "$(dirname -- "$output_stem_argument")" &&
  pwd -P) || {
  echo "output directory must already exist" >&2
  exit 2
}
output_stem=$output_directory/$(basename -- "$output_stem_argument")
output=${output_stem}.tsv
summary=${output_stem}-summary.tsv
manifest=${output_stem}-manifest.tsv
expected_output=$repo_root/common/bench/results/phase23-timer-metric-regression.tsv
if [ "$output" != "$expected_output" ]; then
  echo "OUTPUT must be common/bench/results/phase23-timer-metric-regression.tsv" >&2
  exit 2
fi

run_tmp=$(mktemp -d)
baseline_binary=$run_tmp/timer-baseline
candidate_binary=$run_tmp/timer-candidate
raw_tmp=$run_tmp/raw.tsv
summary_tmp=$run_tmp/summary.tsv
manifest_tmp=$run_tmp/manifest.tsv
invocation_tmp=$run_tmp/invocation.tsv
trap 'rm -f "$baseline_binary" "$candidate_binary" "$raw_tmp" \
  "$summary_tmp" "$manifest_tmp" "$invocation_tmp"; \
  rmdir "$run_tmp" 2>/dev/null || true' EXIT HUP INT TERM

compile_one() {
  source_root=$1
  output_binary=$2
  "$compiler" -O3 -DNDEBUG -std=c++26 -freflection -nostdinc++ -pthread \
    -DOGI_RUNTIME_TEST_HOOKS=1 -DOGI_HOSTED_CXX_RUNTIME=1 -D_GNU_SOURCE \
    -I"$source_root/common/include" -I"$platform_config_include" \
    -I"$source_root/cppmagic/include" "$benchmark_source" \
    -o "$output_binary"
}

compile_one "$baseline_root" "$baseline_binary"
compile_one "$repo_root" "$candidate_binary"
baseline_binary_sha=$(sha256sum "$baseline_binary" | awk '{print $1}')
candidate_binary_sha=$(sha256sum "$candidate_binary" | awk '{print $1}')

online_cpus=$(sed -n '1p' /sys/devices/system/cpu/online 2>/dev/null ||
  printf unavailable)
numa_nodes=$(sed -n '1p' /sys/devices/system/node/online 2>/dev/null ||
  printf unavailable)
governor_before=$(sed -n '1p' \
  "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor" \
  2>/dev/null || printf unavailable)
frequency_before=$(sed -n '1p' \
  "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_cur_freq" \
  2>/dev/null || printf unavailable)
boost_before=$(sed -n '1p' /sys/devices/system/cpu/cpufreq/boost \
  2>/dev/null || printf unavailable)
load_before=$(sed -n '1p' /proc/loadavg 2>/dev/null || printf unavailable)

benchmark_header='schema	family	iterations	batch	required_bytes	supplied_bytes	short_rejected	elapsed_ns	ns_per_operation	completions	expired_results	cancelled_results	metric_expirations	metric_cancellations	shutdown_cancellations	clock_failures	expiry_batches	maximum_expiry_batch	backend_waits	zero_timeout_waits	wake_requests	wake_calls	current	capacity	high_water	rejections	allocations	deallocations	map	unmap	advice	residency	lock	unlock	clock_calls	checksum	status'
printf 'run\tvariant\tmode\t%b\n' "$benchmark_header" > "$raw_tmp"

collect_one() {
  run=$1
  variant=$2
  mode=$3
  binary=$4
  echo "phase23-timer: run=$run variant=$variant mode=$mode" >&2
  if ! taskset -c "$cpu" "$binary" "$mode" \
      "--iterations=$iterations" "--batch=$batch" > "$invocation_tmp"; then
    echo "timer benchmark failed: run=$run variant=$variant mode=$mode" >&2
    sed -n '1,20p' "$invocation_tmp" >&2
    exit 1
  fi
  if ! awk -F '\t' -v expected_header="$(printf '%b' "$benchmark_header")" \
      -v mode="$mode" -v iterations="$iterations" -v batch="$batch" '
        NR == 1 { if ($0 != expected_header || NF != 37) bad = 1; next }
        NR == 2 {
          if (NF != 37 || $1 != 1 || $2 != mode || $3 != iterations ||
              $4 != batch || $37 != 1) bad = 1
          next
        }
        NR > 2 { bad = 1 }
        END { if (NR != 2 || bad) exit 1 }
      ' "$invocation_tmp"; then
    echo "timer benchmark emitted an invalid row" >&2
    sed -n '1,20p' "$invocation_tmp" >&2
    exit 1
  fi
  awk -F '\t' -v OFS='\t' -v run="$run" -v variant="$variant" \
      -v mode="$mode" 'NR == 2 { print run, variant, mode, $0 }' \
      "$invocation_tmp" >> "$raw_tmp"
}

run_pair() {
  run=$1
  mode=$2
  if [ $((run % 2)) -eq 1 ]; then
    collect_one "$run" baseline "$mode" "$baseline_binary"
    collect_one "$run" candidate "$mode" "$candidate_binary"
  else
    collect_one "$run" candidate "$mode" "$candidate_binary"
    collect_one "$run" baseline "$mode" "$baseline_binary"
  fi
}

collect_mode() {
  mode=$1
  collect_one 0 baseline-warmup "$mode" "$baseline_binary"
  collect_one 0 candidate-warmup "$mode" "$candidate_binary"
  run=1
  while [ "$run" -le "$pairs" ]; do
    run_pair "$run" "$mode"
    run=$((run + 1))
  done
}

for mode in timer-expiry timer-cancel-half timer-backend-count; do
  collect_mode "$mode"
done

awk -v expected_iterations="$iterations" -v expected_batch="$batch" \
    -f "$analyzer" "$raw_tmp" > "$summary_tmp"
extension_modes=$(awk -F '\t' '
  $4 == "candidate-over-baseline" && $11 == "extend-to-30" {
    seen[$2] = 1
  }
  END { for (mode in seen) print mode }
' "$summary_tmp")
for mode in $extension_modes; do
  case $mode in
    timer-expiry|timer-cancel-half|timer-backend-count) ;;
    *) echo "analyzer requested an unknown timer mode" >&2; exit 1 ;;
  esac
  run=$((pairs + 1))
  while [ "$run" -le 30 ]; do
    run_pair "$run" "$mode"
    run=$((run + 1))
  done
done

awk -v expected_iterations="$iterations" -v expected_batch="$batch" \
    -f "$analyzer" "$raw_tmp" > "$summary_tmp"
if awk -F '\t' 'NR > 1 &&
    ($11 == "fail" || $11 == "insufficient" ||
     $11 == "extend-to-30" || $11 == "informational-noisy") { exit 1 }' \
    "$summary_tmp"; then
  :
else
  echo "timer metric analysis did not qualify the candidate" >&2
  sed -n '1,100p' "$summary_tmp" >&2
  exit 1
fi

# Recheck every mutable input before publishing evidence. Output temporaries
# live outside both worktrees so a clean status remains meaningful here.
if [ "$(git -C "$baseline_root" rev-parse HEAD)" != "$baseline_head" ] ||
   [ "$(git -C "$baseline_root" rev-parse 'HEAD^{tree}')" != "$baseline_tree" ] ||
   [ -n "$(git -C "$baseline_root" status --porcelain=v1 --untracked-files=all)" ] ||
   [ "$(git -C "$repo_root" rev-parse HEAD)" != "$candidate_head" ] ||
   [ "$(git -C "$repo_root" rev-parse 'HEAD^{tree}')" != "$candidate_tree" ] ||
   [ -n "$(git -C "$repo_root" status --porcelain=v1 --untracked-files=all)" ]; then
  echo "source ref, tree, or clean status changed during timer collection" >&2
  exit 1
fi
if [ "$(sha256sum "$compiler" | awk '{print $1}')" != "$compiler_sha" ] ||
   [ "$(printf '%s\n' "$($compiler -print-search-dirs)" | sha256sum |
      awk '{print $1}')" != "$compiler_search_dirs_sha" ] ||
   [ "$(sha256sum "$linker" | awk '{print $1}')" != "$linker_sha" ] ||
   [ "$(sha256sum "$startup_object" | awk '{print $1}')" != "$startup_object_sha" ] ||
   [ "$(sha256sum "$compiler_libc" | awk '{print $1}')" != "$compiler_libc_sha" ] ||
   [ "$(sha256sum "$compiler_libgcc" | awk '{print $1}')" != "$compiler_libgcc_sha" ] ||
   [ "$(sha256sum "$platform_config" | awk '{print $1}')" != "$platform_config_sha" ] ||
   [ "$(sha256sum "$benchmark_source" | awk '{print $1}')" != "$benchmark_sha" ] ||
   [ "$(sha256sum "$analyzer" | awk '{print $1}')" != "$analyzer_sha" ] ||
   [ "$(sha256sum "$runner_source" | awk '{print $1}')" != "$runner_sha" ] ||
   [ "$(sha256sum "$baseline_binary" | awk '{print $1}')" != "$baseline_binary_sha" ] ||
   [ "$(sha256sum "$candidate_binary" | awk '{print $1}')" != "$candidate_binary_sha" ]; then
  echo "compiler, config, gate source, or benchmark binary changed during collection" >&2
  exit 1
fi

raw_sha=$(sha256sum "$raw_tmp" | awk '{print $1}')
summary_sha=$(sha256sum "$summary_tmp" | awk '{print $1}')
{
  printf 'schema\t1\n'
  printf 'utc\t%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  printf 'baseline_ref\t%s\n' "$baseline_head"
  printf 'baseline_tree\t%s\n' "$baseline_tree"
  printf 'baseline_clean\tyes\n'
  printf 'baseline_status_sha256\t%s\n' "$baseline_status_sha"
  printf 'candidate_ref\t%s\n' "$candidate_head"
  printf 'candidate_tree\t%s\n' "$candidate_tree"
  printf 'candidate_clean\tyes\n'
  printf 'candidate_status_sha256\t%s\n' "$candidate_status_sha"
  printf 'baseline_source_root\t%s\n' "$baseline_root"
  printf 'candidate_source_root\t%s\n' "$repo_root"
  printf 'baseline_common_include_tree\t%s\n' "$baseline_common_tree"
  printf 'candidate_common_include_tree\t%s\n' "$candidate_common_tree"
  printf 'baseline_cppmagic_include_tree\t%s\n' "$baseline_cppmagic_tree"
  printf 'candidate_cppmagic_include_tree\t%s\n' "$candidate_cppmagic_tree"
  printf 'baseline_timer_blob\t%s\n' "$baseline_timer_blob"
  printf 'candidate_timer_blob\t%s\n' "$candidate_timer_blob"
  printf 'baseline_binary_sha256\t%s\n' "$baseline_binary_sha"
  printf 'candidate_binary_sha256\t%s\n' "$candidate_binary_sha"
  printf 'benchmark_source_sha256\t%s\n' "$benchmark_sha"
  printf 'runner_source_sha256\t%s\n' "$runner_sha"
  printf 'analysis_source_sha256\t%s\n' "$analyzer_sha"
  printf 'platform_config\t%s\n' "$platform_config"
  printf 'platform_config_sha256\t%s\n' "$platform_config_sha"
  printf 'compiler_argument\t%s\n' "$compiler_argument"
  printf 'compiler_path\t%s\n' "$compiler"
  printf 'compiler_sha256\t%s\n' "$compiler_sha"
  printf 'compiler_version\t%s\n' "$compiler_version"
  printf 'target_triple\t%s\n' "$target_triple"
  printf 'compiler_sysroot\t%s\n' "$compiler_sysroot"
  printf 'compiler_search_dirs_sha256\t%s\n' "$compiler_search_dirs_sha"
  printf 'linker_path\t%s\n' "$linker"
  printf 'linker_sha256\t%s\n' "$linker_sha"
  printf 'linker_version\t%s\n' "$linker_version"
  printf 'startup_object\t%s\n' "$startup_object"
  printf 'startup_object_sha256\t%s\n' "$startup_object_sha"
  printf 'compiler_libc\t%s\n' "$compiler_libc"
  printf 'compiler_libc_sha256\t%s\n' "$compiler_libc_sha"
  printf 'compiler_libgcc\t%s\n' "$compiler_libgcc"
  printf 'compiler_libgcc_sha256\t%s\n' "$compiler_libgcc_sha"
  printf 'compile_options\t-O3 -DNDEBUG -std=c++26 -freflection -nostdinc++ -pthread\n'
  printf 'compile_definitions\tOGI_RUNTIME_TEST_HOOKS=1 OGI_HOSTED_CXX_RUNTIME=1 _GNU_SOURCE\n'
  printf 'compile_argv_order\tcompiler,compile_options,compile_definitions,variant common/include,platform config include,variant cppmagic/include,shared benchmark source,-o,variant binary\n'
  printf 'raw_sha256\t%s\n' "$raw_sha"
  printf 'summary_sha256\t%s\n' "$summary_sha"
  printf 'requested_pairs\t%s\n' "$pairs"
  for mode in timer-expiry timer-cancel-half timer-backend-count; do
    printf '%s_pairs\t%s\n' "$(printf '%s' "$mode" | tr '-' '_')" \
      "$(awk -F '\t' -v mode="$mode" \
          '$2 == mode && $4 == "baseline" { print $5; exit }' \
          "$summary_tmp")"
  done
  printf 'iterations_per_mode\t%s\n' "$iterations"
  printf 'timer_capacity_and_batch\t%s\n' "$batch"
  printf 'process_cpuset\t%s\n' "$cpu"
  printf 'decision_policy\t15 alternating pairs; extend unstable modes to 30 when either side MAD/median exceeds 3%%; reject still-noisy modes; every stable candidate median <= 1.05 * baseline\n'
  printf 'end_recheck\trefs,trees,clean statuses,compiler/search dirs/linker/startup/libc/libgcc,config,gate sources,and binaries unchanged\n'
  printf 'uname\t%s\n' "$(uname -a)"
  printf 'host_ldd\t%s\n' "$(ldd --version 2>&1 | sed -n '1p')"
  printf 'cpu_model\t%s\n' \
    "$(sed -n 's/^model name[[:space:]]*: //p' /proc/cpuinfo 2>/dev/null | sed -n '1p')"
  printf 'cpu_microcode\t%s\n' \
    "$(sed -n 's/^microcode[[:space:]]*: //p' /proc/cpuinfo 2>/dev/null | sed -n '1p')"
  printf 'online_cpus\t%s\n' "$online_cpus"
  printf 'numa_nodes\t%s\n' "$numa_nodes"
  printf 'governor_before\t%s\n' "$governor_before"
  printf 'governor_after\t%s\n' \
    "$(sed -n '1p' "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor" 2>/dev/null || printf unavailable)"
  printf 'frequency_khz_before\t%s\n' "$frequency_before"
  printf 'frequency_khz_after\t%s\n' \
    "$(sed -n '1p' "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_cur_freq" 2>/dev/null || printf unavailable)"
  printf 'boost_before\t%s\n' "$boost_before"
  printf 'boost_after\t%s\n' \
    "$(sed -n '1p' /sys/devices/system/cpu/cpufreq/boost 2>/dev/null || printf unavailable)"
  printf 'load_average_before\t%s\n' "$load_before"
  printf 'load_average_after\t%s\n' \
    "$(sed -n '1p' /proc/loadavg 2>/dev/null || printf unavailable)"
} > "$manifest_tmp"

mv "$raw_tmp" "$output"
mv "$summary_tmp" "$summary"
mv "$manifest_tmp" "$manifest"
