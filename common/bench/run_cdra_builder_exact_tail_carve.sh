#!/bin/sh
set -eu

if [ "$#" -lt 4 ] || [ "$#" -gt 6 ]; then
  echo "usage: $0 FROZEN_GUARD CANDIDATE REBUILT_GUARD OUTPUT_STEM [ITERATIONS [LEAF_BYTES]]" >&2
  exit 2
fi

frozen_guard=$(readlink -f "$1")
candidate=$(readlink -f "$2")
rebuilt_guard=$(readlink -f "$3")
output_stem=$4
iterations=${5:-512}
leaf_bytes=${6:-}
for binary in "$frozen_guard" "$candidate" "$rebuilt_guard"; do
  if [ ! -x "$binary" ]; then
    echo "benchmark is not executable: $binary" >&2
    exit 2
  fi
done
case "$iterations" in
  *[!0-9]*|'') echo "iterations must be a positive integer" >&2; exit 2 ;;
esac
if [ "$iterations" -eq 0 ]; then
  echo "iterations must be non-zero" >&2
  exit 2
fi

reference_leaf=$($frozen_guard --leaf-bytes)
if [ "$($candidate --leaf-bytes)" != "$reference_leaf" ] ||
   [ "$($rebuilt_guard --leaf-bytes)" != "$reference_leaf" ]; then
  echo "exact-tail-carve benchmark leaf geometry mismatch" >&2
  exit 2
fi
if [ -z "$leaf_bytes" ]; then leaf_bytes=$reference_leaf; fi
if [ "$leaf_bytes" != "$reference_leaf" ]; then
  echo "expected leaf bytes $leaf_bytes, binaries report $reference_leaf" >&2
  exit 2
fi
case "$leaf_bytes" in
  4096) expected_guard=70cbfee53b0a6f3965f163a2d689860c46f947678382bac8a445560314028675 ;;
  16384) expected_guard=e98060d809a94a0423e0255a320a2a74d2f5d4abf48f8e8989e321cd8247417a ;;
  *) echo "leaf bytes must be 4096 or 16384" >&2; exit 2 ;;
esac
if ! cmp -s "$frozen_guard" "$rebuilt_guard"; then
  echo "exact-tail-carve unused-API guard binaries differ" >&2
  exit 1
fi
guard_hash=$(sha256sum "$rebuilt_guard" | awk '{print $1}')
if [ "$guard_hash" != "$expected_guard" ]; then
  echo "exact-tail-carve guard hash differs from pre-edit freeze" >&2
  exit 1
fi

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
analyzer=$script_dir/analyze_cdra_builder_exact_tail_carve.sh
raw=${output_stem}-raw.tsv
summary=${output_stem}-summary.tsv
comparisons=${output_stem}-comparisons.tsv
assessment=${output_stem}-assessment.tsv
manifest=${output_stem}-manifest.tsv
mkdir -p "$(dirname -- "$output_stem")"

release_composite_hash=$(awk '
  /\[\[nodiscard\]\] expected<void, cdra_errc> release_composite\(/ { capture = 1 }
  capture { print }
  capture && /^  }$/ { exit }
' "$repo_root/common/experimental/include/ogi/experimental/cdra.hpp" |
  sha256sum | awk '{print $1}')
try_release_hash=$(awk '
  /\[\[nodiscard\]\] expected<void, cdra_builder_error> try_release\(\)/ { capture = 1 }
  capture { print }
  capture && /^  }$/ { exit }
' "$repo_root/common/experimental/include/ogi/experimental/cdra_planned_builder.hpp" |
  sha256sum | awk '{print $1}')
abandon_hash=$(awk '
  /try_abandon_unconstructed\(\) noexcept/ { capture = 1 }
  capture { print }
  capture && /^  }$/ { exit }
' "$repo_root/common/experimental/include/ogi/experimental/cdra_planned_builder.hpp" |
  sha256sum | awk '{print $1}')
if [ "$release_composite_hash" != b1baae3d1f71d888b7cbeb0c15ee27507e3df3bc13e551151e684e7ed7afb828 ] ||
   [ "$try_release_hash" != c23ece4986e99ab0e2381e9b925db35d01a249f7a9ed84412e12bdd5726441a5 ] ||
   [ "$abandon_hash" != 3644b341816fc778b306cb5adef5bf0c44e310d3be6bc973a6eb10ff3068a730 ]; then
  echo "a frozen CDRA lifecycle body changed" >&2
  exit 1
fi

provenance_files='common/experimental/include/ogi/experimental/cdra.hpp
common/experimental/include/ogi/experimental/cdra_planned_builder.hpp
common/experimental/test/cdra_strict_compile.cpp
common/experimental/README.md
common/bench/bench_cdra_builder_exact_tail_carve.cpp
common/bench/analyze_cdra_builder_exact_tail_carve.sh
common/bench/run_cdra_builder_exact_tail_carve.sh
common/test/test_cdra.cpp
common/test/test_cdra_frontier.cpp
common/test/test_cdra_planned_builder.cpp
common/test/test_cdra_exact_tail_carve.cpp
common/test/test_cdra_builder_exact_tail_carve_benchmark_analyzer.sh
common/CMakeLists.txt
PLAN-CDRA-BUILDER-EXACT-TAIL-CARVE.md'

source_bundle_hash() {
  for artifact in $provenance_files; do
    if [ ! -f "$repo_root/$artifact" ]; then
      echo "missing exact-tail-carve provenance source: $artifact" >&2
      return 1
    fi
  done
  for artifact in $provenance_files; do sha256sum "$repo_root/$artifact"; done |
    sha256sum | awk '{print $1}'
}

source_head=$(git -C "$repo_root" rev-parse HEAD)
source_status=$(git -C "$repo_root" status --short | sha256sum | awk '{print $1}')
source_bundle_initial=$(source_bundle_hash)
frozen_hash_initial=$(sha256sum "$frozen_guard" | awk '{print $1}')
candidate_hash_initial=$(sha256sum "$candidate" | awk '{print $1}')
rebuilt_hash_initial=$(sha256sum "$rebuilt_guard" | awk '{print $1}')
analyzer_hash_initial=$(sha256sum "$analyzer" | awk '{print $1}')
runner_hash_initial=$(sha256sum "$0" | awk '{print $1}')
build_root=$(dirname -- "$(dirname -- "$candidate")")
cache=$build_root/CMakeCache.txt
cache_hash_initial=missing
if [ -r "$cache" ]; then
  cache_hash_initial=$(sha256sum "$cache" | awk '{print $1}')
fi

temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-builder-carve.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM
raw_temporary=$temporary_dir/raw.tsv
summary_temporary=$temporary_dir/summary.tsv
comparisons_temporary=$temporary_dir/comparisons.tsv
assessment_temporary=$temporary_dir/assessment.tsv
benchmark_header='schema\tscale\tvariant\toperations\telapsed_ns\tplanned_leaves\ttarget_leaves\tretained_leaves\treleased_leaves\tplanned_bytes\tretained_bytes\treleased_bytes\toriginal_segments\tretained_segments\treleased_segments\tplanned_elements\ttarget_elements\tretained_element_capacity\tunused_element_capacity\treleased_element_capacity\tlive_elements\toperation_constructors\toperation_copy_moves\toperation_destructors\tretained_pointer_failures\tlive_value_failures\tallocation_calls\trelease_calls\trebuilds\townership_validation_nodes\trelease_parent_nodes\tbuilder_full_token_validations\tfull_recovery\tchecksum\ttimer_boundaries'
printf 'pair\tposition\tsample\t%b\n' "$benchmark_header" > "$raw_temporary"

allowed=$(sed -n 's/^Cpus_allowed_list:[[:space:]]*//p' /proc/self/status)
cpu=$(printf '%s\n' "$allowed" | sed 's/[-,].*$//')
case "$cpu" in
  *[!0-9]*|'') echo "cannot select a CPU from Cpus_allowed_list=$allowed" >&2; exit 2 ;;
esac

binary_for_variant() {
  case "$1" in
    whole_*|hold_*|rebuild_*) printf '%s\n' "$frozen_guard" ;;
    actual_*|direct_*) printf '%s\n' "$candidate" ;;
    *) return 1 ;;
  esac
}

run_binary() {
  run_variant=$1
  run_scale=$2
  selected_binary=$(binary_for_variant "$run_variant")
  output=$(LC_ALL=C taskset -c "$cpu" "$selected_binary" "$run_variant" \
    "$run_scale" "$iterations") || {
    echo "CDRA exact-tail-carve benchmark failed: variant=$run_variant scale=$run_scale" >&2
    exit 1
  }
  header=$(printf '%s\n' "$output" | sed -n '1p')
  row=$(printf '%s\n' "$output" | sed -n '2p')
  expected_header=$(printf '%b' "$benchmark_header")
  if [ "$header" != "$expected_header" ] || [ -z "$row" ] ||
     [ "$(printf '%s\n' "$output" | wc -l | tr -d ' ')" -ne 2 ]; then
    echo "invalid CDRA exact-tail-carve output: variant=$run_variant scale=$run_scale" >&2
    exit 1
  fi
}

scales='small cache standard'
reverse_scales='standard cache small'
variants='actual_packed direct_packed whole_packed hold_packed rebuild_packed actual_frontier direct_frontier whole_frontier hold_frontier rebuild_frontier'
reverse_variants='rebuild_frontier hold_frontier whole_frontier direct_frontier actual_frontier rebuild_packed hold_packed whole_packed direct_packed actual_packed'

for scale in $scales; do
  for variant in $variants; do run_binary "$variant" "$scale"; done
done

run_matrix() {
  pair=$1
  position=$2
  matrix_scales=$3
  matrix_variants=$4
  for scale in $matrix_scales; do
    for variant in $matrix_variants; do
      run_binary "$variant" "$scale"
      printf '%s\t%s\t%s\t%s\n' "$pair" "$position" "$pair" "$row" \
        >> "$raw_temporary"
    done
  done
}

pair=1
while [ "$pair" -le 15 ]; do
  if [ $((pair % 2)) -eq 1 ]; then
    run_matrix "$pair" AB "$scales" "$variants"
  else
    run_matrix "$pair" BA "$reverse_scales" "$reverse_variants"
  fi
  pair=$((pair + 1))
done

analyze() {
  "$analyzer" "$raw_temporary" "$summary_temporary" \
    "$comparisons_temporary" "$assessment_temporary"
}
if ! analyze; then
  cp "$raw_temporary" "${output_stem}-rejected-raw.tsv"
  echo "exact-tail-carve analyzer rejected the initial matrix" >&2
  exit 1
fi

need_extension=$(awk -F '\t' '
  NR > 1 && ($1 == "cache" || $1 == "standard") && $7 + 0 > 3 { needed = 1 }
  END { print needed ? 1 : 0 }
' "$summary_temporary")
comparison_extension=$(awk -F '\t' '
  function abs(v) { return v < 0 ? -v : v }
  NR > 1 && ($1 == "cache" || $1 == "standard") &&
      (($3 == "actual_direct" &&
        (abs(($8 + 0) - 1.10) <= 0.02 || abs(($9 + 0) - 100) <= 20)) ||
       ($3 == "actual_rebuild" &&
        (abs(($8 + 0) - 0.75) <= 0.02 || abs(($9 + 0) + 100) <= 20))) {
    needed = 1
  }
  END { print needed ? 1 : 0 }
' "$comparisons_temporary")
if [ "$comparison_extension" -eq 1 ]; then need_extension=1; fi

final_pairs=15
if [ "$need_extension" -eq 1 ]; then
  pair=16
  while [ "$pair" -le 30 ]; do
    if [ $((pair % 2)) -eq 1 ]; then
      run_matrix "$pair" AB "$scales" "$variants"
    else
      run_matrix "$pair" BA "$reverse_scales" "$reverse_variants"
    fi
    pair=$((pair + 1))
  done
  final_pairs=30
  if ! analyze; then
    cp "$raw_temporary" "${output_stem}-rejected-raw.tsv"
    echo "exact-tail-carve analyzer rejected the extended matrix" >&2
    exit 1
  fi
fi

if ! grep -q '^campaign[[:space:]]*eligible' "$assessment_temporary"; then
  cp "$raw_temporary" "${output_stem}-rejected-raw.tsv"
  cp "$summary_temporary" "${output_stem}-rejected-summary.tsv"
  cp "$comparisons_temporary" "${output_stem}-rejected-comparisons.tsv"
  cp "$assessment_temporary" "${output_stem}-rejected-assessment.tsv"
  echo "exact-tail-carve candidate missed a precommitted gate" >&2
  exit 1
fi

source_bundle_final=$(source_bundle_hash)
frozen_hash_final=$(sha256sum "$frozen_guard" | awk '{print $1}')
candidate_hash_final=$(sha256sum "$candidate" | awk '{print $1}')
rebuilt_hash_final=$(sha256sum "$rebuilt_guard" | awk '{print $1}')
analyzer_hash_final=$(sha256sum "$analyzer" | awk '{print $1}')
runner_hash_final=$(sha256sum "$0" | awk '{print $1}')
cache_hash_final=missing
if [ -r "$cache" ]; then cache_hash_final=$(sha256sum "$cache" | awk '{print $1}'); fi
if [ "$source_bundle_final" != "$source_bundle_initial" ] ||
   [ "$frozen_hash_final" != "$frozen_hash_initial" ] ||
   [ "$candidate_hash_final" != "$candidate_hash_initial" ] ||
   [ "$rebuilt_hash_final" != "$rebuilt_hash_initial" ] ||
   [ "$analyzer_hash_final" != "$analyzer_hash_initial" ] ||
   [ "$runner_hash_final" != "$runner_hash_initial" ] ||
   [ "$cache_hash_final" != "$cache_hash_initial" ] ||
   ! cmp -s "$frozen_guard" "$rebuilt_guard"; then
  echo "exact-tail-carve source, binary, tool, cache, or guard changed during collection" >&2
  exit 1
fi

mv "$raw_temporary" "$raw"
mv "$summary_temporary" "$summary"
mv "$comparisons_temporary" "$comparisons"
mv "$assessment_temporary" "$assessment"

compiler=$(awk -F= '$1 ~ /^CMAKE_CXX_COMPILER:/ { print $2; exit }' "$cache" 2>/dev/null || true)
if [ -z "$compiler" ]; then compiler=unknown; fi
model=$(sed -n 's/^model name[[:space:]]*:[[:space:]]*//p' /proc/cpuinfo | sed -n '1p')
governor=unknown
if [ -r "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor" ]; then
  governor=$(sed -n '1p' "/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor")
fi

{
  printf 'field\tvalue\n'
  printf 'schema\tcdra-builder-exact-tail-carve-manifest-v1\n'
  printf 'source_head\t%s\n' "$source_head"
  printf 'source_status_sha256\t%s\n' "$source_status"
  printf 'baseline_head\t2f304dbf5a244753b9a3deccd86d33a3451cb583\n'
  printf 'baseline_cdra_header_sha256\tab3e64da56d0909c0c424e17aceb29e379bcba018fa54d0b2949a7a0bc45c538\n'
  printf 'baseline_builder_header_sha256\t0aedbe8af682cf528b22931f8d1cefd573f580769b86072f90a4b686f163e172\n'
  printf 'release_composite_body_sha256\t%s\n' "$release_composite_hash"
  printf 'try_release_body_sha256\t%s\n' "$try_release_hash"
  printf 'try_abandon_body_sha256\t%s\n' "$abandon_hash"
  printf 'frozen_guard\t%s\n' "$frozen_guard"
  printf 'rebuilt_guard\t%s\n' "$rebuilt_guard"
  printf 'guard_sha256\t%s\n' "$guard_hash"
  printf 'guard_identity\tpass\n'
  printf 'candidate\t%s\n' "$candidate"
  printf 'candidate_sha256\t%s\n' "$candidate_hash_final"
  printf 'utc_collected\t%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  printf 'uname\t%s\n' "$(uname -a)"
  printf 'cpu_model\t%s\n' "$model"
  printf 'cpus_allowed_list\t%s\n' "$allowed"
  printf 'pinned_cpu\t%s\n' "$cpu"
  printf 'cpu_governor\t%s\n' "$governor"
  printf 'compiler\t%s\n' "$compiler"
  if [ "$compiler" != unknown ]; then
    printf 'compiler_version\t%s\n' "$("$compiler" --version | sed -n '1p')"
  fi
  printf 'iterations\t%s\n' "$iterations"
  printf 'leaf_bytes\t%s\n' "$leaf_bytes"
  printf 'warmups_per_group\t1\n'
  printf 'initial_pairs\t15\n'
  printf 'extension_triggered\t%s\n' "$need_extension"
  printf 'final_pairs\t%s\n' "$final_pairs"
  printf 'groups\t30\n'
  printf 'arena_bytes\t%s\n' "$((1 << 32))"
  printf 'actual_direct_ratio_gate\t1.10\n'
  printf 'actual_direct_overhead_gate_ns\t100\n'
  printf 'actual_rebuild_ratio_gate\t0.75\n'
  printf 'actual_rebuild_savings_gate_ns\t100\n'
  printf 'decisive_mad_gate_percent\t3\n'
  printf 'analyzer_sha256\t%s\n' "$analyzer_hash_final"
  printf 'runner_sha256\t%s\n' "$runner_hash_final"
  printf 'source_bundle_sha256\t%s\n' "$source_bundle_final"
  printf 'cmake_cache_sha256\t%s\n' "$cache_hash_final"
  printf 'raw_sha256\t%s\n' "$(sha256sum "$raw" | awk '{print $1}')"
  printf 'summary_sha256\t%s\n' "$(sha256sum "$summary" | awk '{print $1}')"
  printf 'comparisons_sha256\t%s\n' "$(sha256sum "$comparisons" | awk '{print $1}')"
  printf 'assessment_sha256\t%s\n' "$(sha256sum "$assessment" | awk '{print $1}')"
  for artifact in $provenance_files; do
    printf 'source:%s\t%s\n' "$artifact" \
      "$(sha256sum "$repo_root/$artifact" | awk '{print $1}')"
  done
} > "$manifest"

printf 'exact-tail-carve gates passed; wrote %s through %s (%s samples/group)\n' \
  "$raw" "$manifest" "$final_pairs"
