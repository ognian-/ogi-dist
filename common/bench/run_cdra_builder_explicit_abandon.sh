#!/bin/sh
set -eu

if [ "$#" -lt 5 ] || [ "$#" -gt 7 ]; then
  echo "usage: $0 BASELINE_ACTUAL CANDIDATE_ACTUAL BASELINE_GUARD CANDIDATE_GUARD OUTPUT_STEM [ITERATIONS [LEAF_BYTES]]" >&2
  exit 2
fi

baseline_actual=$(readlink -f "$1")
candidate_actual=$(readlink -f "$2")
baseline_guard=$(readlink -f "$3")
candidate_guard=$(readlink -f "$4")
output_stem=$5
iterations=${6:-32768}
leaf_bytes=${7:-}

for binary in "$baseline_actual" "$candidate_actual" "$baseline_guard" \
              "$candidate_guard"; do
  if [ ! -x "$binary" ]; then
    echo "benchmark is not executable: $binary" >&2
    exit 2
  fi
done

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
baseline_dispatch=$script_dir/cdra_builder_explicit_abandon_baseline_dispatch.sh
candidate_dispatch=$script_dir/cdra_builder_explicit_abandon_candidate_dispatch.sh
inner_runner=$script_dir/run_cdra_builder_empty_release.sh
manifest=${output_stem}-manifest.tsv
assessment=${output_stem}-assessment.tsv
comparisons=${output_stem}-comparisons.tsv
build_root=$(dirname -- "$(dirname -- "$candidate_actual")")
cache=$build_root/CMakeCache.txt

for tool in "$baseline_dispatch" "$candidate_dispatch" "$inner_runner"; do
  if [ ! -x "$tool" ]; then
    echo "required campaign tool is not executable: $tool" >&2
    exit 2
  fi
done

reference_leaf=$($baseline_actual --leaf-bytes)
for binary in "$candidate_actual" "$baseline_guard" "$candidate_guard"; do
  if [ "$($binary --leaf-bytes)" != "$reference_leaf" ]; then
    echo "benchmark leaf geometry mismatch" >&2
    exit 2
  fi
done
if [ -z "$leaf_bytes" ]; then leaf_bytes=$reference_leaf; fi
if [ "$leaf_bytes" != "$reference_leaf" ]; then
  echo "expected leaf bytes $leaf_bytes, binaries report $reference_leaf" >&2
  exit 2
fi

case "$leaf_bytes" in
  4096) ratio_gate=0.97; savings_gate=35 ;;
  16384) ratio_gate=0.98; savings_gate=20 ;;
  *) echo "leaf bytes must be 4096 or 16384" >&2; exit 2 ;;
esac

if ! cmp -s "$baseline_guard" "$candidate_guard"; then
  echo "unused-API guard binaries differ" >&2
  exit 1
fi

try_release_hash=$(awk '
  /\[\[nodiscard\]\] expected<void, cdra_builder_error> try_release\(\)/ {
    capture = 1
  }
  capture { print }
  capture && /^  }$/ { exit }
' "$repo_root/common/experimental/include/ogi/experimental/cdra_planned_builder.hpp" |
  sha256sum | awk '{print $1}')
expected_try_release_hash=c23ece4986e99ab0e2381e9b925db35d01a249f7a9ed84412e12bdd5726441a5
if [ "$try_release_hash" != "$expected_try_release_hash" ]; then
  echo "try_release body changed: $try_release_hash" >&2
  exit 1
fi

cache_hash_before=missing
if [ -r "$cache" ]; then
  cache_hash_before=$(sha256sum "$cache" | awk '{print $1}')
fi
hashes_before=$(for artifact in "$baseline_actual" "$candidate_actual" \
                               "$baseline_guard" "$candidate_guard" "$0" \
                               "$baseline_dispatch" "$candidate_dispatch"; do
  sha256sum "$artifact"
done)

export OGI_CDRA_ABANDON_BASELINE_ACTUAL=$baseline_actual
export OGI_CDRA_ABANDON_CANDIDATE_ACTUAL=$candidate_actual
export OGI_CDRA_ABANDON_BASELINE_GUARD=$baseline_guard
export OGI_CDRA_ABANDON_CANDIDATE_GUARD=$candidate_guard
export CDRA_EMPTY_REQUIRE_ACTUAL_SAVINGS=1

"$inner_runner" "$baseline_dispatch" "$candidate_dispatch" "$output_stem" \
  "$iterations" "$leaf_bytes"

hashes_after=$(for artifact in "$baseline_actual" "$candidate_actual" \
                              "$baseline_guard" "$candidate_guard" "$0" \
                              "$baseline_dispatch" "$candidate_dispatch"; do
  sha256sum "$artifact"
done)
cache_hash_after=missing
if [ -r "$cache" ]; then
  cache_hash_after=$(sha256sum "$cache" | awk '{print $1}')
fi
if [ "$hashes_before" != "$hashes_after" ] ||
   [ "$cache_hash_before" != "$cache_hash_after" ] ||
   ! cmp -s "$baseline_guard" "$candidate_guard"; then
  echo "campaign binaries or runner changed during collection" >&2
  exit 1
fi

if ! grep -q '^empty_release_candidate[[:space:]]*eligible' "$assessment"; then
  echo "explicit abandon missed a timing or validation gate" >&2
  exit 1
fi

actual_eligible=$(awk -F '\t' '
  NR > 1 && $1 == "release_empty" && ($2 == "cache" || $2 == "standard") &&
      $3 ~ /^actual_candidate_/ && $15 == "eligible" { ++count }
  END { print count + 0 }
' "$comparisons")
if [ "$actual_eligible" -ne 4 ]; then
  echo "explicit abandon missed an actual-API ratio or savings gate" >&2
  exit 1
fi

cache_hash=$cache_hash_after
production_header_hash=$(sha256sum \
  "$repo_root/common/experimental/include/ogi/experimental/cdra_planned_builder.hpp" |
  awk '{print $1}')

provenance_files='common/bench/bench_cdra_builder_teardown.cpp
common/bench/bench_cdra_builder_empty_release.cpp
common/bench/analyze_cdra_builder_empty_release.sh
common/bench/run_cdra_builder_empty_release.sh
common/bench/cdra_builder_explicit_abandon_baseline_dispatch.sh
common/bench/cdra_builder_explicit_abandon_candidate_dispatch.sh
common/bench/run_cdra_builder_explicit_abandon.sh
common/test/test_cdra_builder_empty_release_benchmark_analyzer.sh
common/test/test_cdra_planned_builder.cpp
common/experimental/test/cdra_strict_compile.cpp
common/experimental/README.md
common/CMakeLists.txt
PLAN-CDRA-BUILDER-EXPLICIT-ABANDON.md'

{
  printf 'explicit_schema\tcdra-builder-explicit-abandon-manifest-v1\n'
  printf 'explicit_baseline_actual\t%s\n' "$baseline_actual"
  printf 'explicit_baseline_actual_sha256\t%s\n' \
    "$(sha256sum "$baseline_actual" | awk '{print $1}')"
  printf 'explicit_candidate_actual\t%s\n' "$candidate_actual"
  printf 'explicit_candidate_actual_sha256\t%s\n' \
    "$(sha256sum "$candidate_actual" | awk '{print $1}')"
  printf 'explicit_baseline_guard\t%s\n' "$baseline_guard"
  printf 'explicit_candidate_guard\t%s\n' "$candidate_guard"
  printf 'explicit_guard_sha256\t%s\n' \
    "$(sha256sum "$candidate_guard" | awk '{print $1}')"
  printf 'explicit_guard_identity\tpass\n'
  printf 'try_release_body_sha256\t%s\n' "$try_release_hash"
  printf 'production_header_sha256\t%s\n' "$production_header_hash"
  printf 'actual_ratio_gate\t%s\n' "$ratio_gate"
  printf 'actual_savings_gate_ns\t%s\n' "$savings_gate"
  printf 'actual_eligible_groups\t%s\n' "$actual_eligible"
  printf 'explicit_cmake_cache_sha256\t%s\n' "$cache_hash"
  for artifact in $provenance_files; do
    if [ ! -f "$repo_root/$artifact" ]; then
      echo "missing explicit-abandon provenance source: $artifact" >&2
      exit 1
    fi
    printf 'explicit_source:%s\t%s\n' "$artifact" \
      "$(sha256sum "$repo_root/$artifact" | awk '{print $1}')"
  done
} >> "$manifest"

printf 'explicit abandon gates passed; guard binary is exact; augmented %s\n' \
  "$manifest"
