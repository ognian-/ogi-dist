#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
bench_dir=$script_dir/../bench
screen_analyzer=$bench_dir/analyze_compiled_motif_host_screen.sh
occasion_analyzer=$bench_dir/analyze_compiled_motif_host_qualification.sh
cross_analyzer=$bench_dir/analyze_compiled_motif_host_occasions.sh
temporary=$(mktemp -d "${TMPDIR:-/tmp}/ogi-compiled-motif-host-analyzer.XXXXXX")
trap 'rm -r -- "$temporary"' EXIT HUP INT TERM

benchmark_header='schema\trecipe\toccupancy\treuse\tvariant\toperations\telapsed_ns\tsegment_count\tgroup_count\trepeat_blocks\tobject_count\tobject_bytes\trequired_bytes\tpadding_bytes\trequired_alignment\tcaller_bytes\tinner_generations\tbind_calls\tunbind_calls\trecycle_calls\ttyped_accesses\tmotif_iterations\ttransaction_calls\tclosure_calls\tstate_commits\ttyped_state_bytes\taccess_bytes\tgroup_view_bytes\tmotif_view_bytes\tborrowed_region_bytes\tbump_bytes\tconstructors\tcopy_moves\tdestructors\tstable_address_failures\tlive_value_failures\tguard_failures\tchecksum\ttimer_boundaries\tcpu_start\tcpu_end\tvoluntary_context_switches\tinvoluntary_context_switches\tcalibration_ticks\tcalibration_ns'
screen_header="cpu\tsample\tfrequency_before_khz\tfrequency_after_khz\t$benchmark_header"
occasion_header="occasion\tgeometry\tround\tpair\tposition\tside\trequested_cpu\tfrequency_before_khz\tfrequency_after_khz\t$benchmark_header"

emit_metrics() {
  output=$1 geometry=$2 recipe=$3 time=$4 cpu=$5 involuntary=$6 calibration_ticks=$7
  operations=131072
  inner=524288
  scale=$((geometry / 4096))
  if [ "$recipe" = dense ]; then
    groups=3
    objects=$((45 * scale))
    object_bytes=$((3200 * scale))
    required=$((3200 * scale))
    padding=0
    alignment=8
    checksum=$((100000 + geometry))
  else
    groups=$((16 * scale + 1))
    objects=$((34 * scale))
    object_bytes=$((2240 * scale))
    required=$((3200 * scale))
    padding=$((960 * scale))
    alignment=128
    checksum=$((200000 + geometry))
  fi
  elapsed=$((operations * time))
  lifetimes=$((inner * objects))
  printf 'compiled-motif-confirmation-v2\t%s\thigh\t4\tmanual_direct' "$recipe" >> "$output"
  printf '\t%s\t%s\t0\t%s\t0\t%s\t%s\t%s\t%s\t%s\t%s\t%s' \
    "$operations" "$elapsed" "$groups" "$objects" "$object_bytes" \
    "$required" "$padding" "$alignment" "$geometry" "$inner" >> "$output"
  printf '\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t32\t0' >> "$output"
  printf '\t%s\t0\t%s\t0\t0\t0\t%s\t2\t%s\t%s\t0\t%s\t%s\t10000000\n' \
    "$lifetimes" "$lifetimes" "$checksum" "$cpu" "$cpu" \
    "$involuntary" "$calibration_ticks" >> "$output"
}

expect_status() {
  expected=$1
  shift
  status=0
  "$@" || status=$?
  if [ "$status" -ne "$expected" ]; then
    echo "expected status $expected, got $status: $*" >&2
    exit 1
  fi
}

run_screen() {
  input=$1 stem=$2
  "$screen_analyzer" "$input" "$temporary/$stem-summary.tsv" \
    "$temporary/$stem-assessment.tsv" 2
}

valid_screen=$temporary/valid-screen.tsv
printf '%b\n' "$screen_header" > "$valid_screen"
for cpu in 0 1; do
  sample=1
  while [ "$sample" -le 12 ]; do
    printf '%s\t%s\t3000000\t3000000\t' "$cpu" "$sample" >> "$valid_screen"
    emit_metrics "$valid_screen" 4096 padded 1000 "$cpu" 0 24000000
    sample=$((sample + 1))
  done
done
run_screen "$valid_screen" valid-screen
grep -q '^decision[[:space:]]*qualify$' "$temporary/valid-screen-assessment.tsv"
grep -q '^selected_cpu[[:space:]]*0$' "$temporary/valid-screen-assessment.tsv"

awk -F '\t' -v OFS='\t' 'NR == 2 {$37 = 1} {print}' \
  "$valid_screen" > "$temporary/screen-copy.tsv"
expect_status 4 run_screen "$temporary/screen-copy.tsv" screen-copy
awk -F '\t' -v OFS='\t' '$2 == 1 {$47 = 2} {print}' \
  "$valid_screen" > "$temporary/screen-scheduler.tsv"
expect_status 4 run_screen "$temporary/screen-scheduler.tsv" screen-scheduler
awk -F '\t' -v OFS='\t' 'NR == 2 {$44 = 9} {print}' \
  "$valid_screen" > "$temporary/screen-cpu.tsv"
expect_status 5 run_screen "$temporary/screen-cpu.tsv" screen-cpu
awk -F '\t' -v OFS='\t' 'NR == 2 {$3 = 0} {print}' \
  "$valid_screen" > "$temporary/screen-frequency.tsv"
expect_status 5 run_screen "$temporary/screen-frequency.tsv" screen-frequency
sed '$d' "$valid_screen" > "$temporary/screen-missing.tsv"
expect_status 5 run_screen "$temporary/screen-missing.tsv" screen-missing
cp "$valid_screen" "$temporary/screen-duplicate.tsv"
sed -n '2p' "$valid_screen" >> "$temporary/screen-duplicate.tsv"
expect_status 3 run_screen "$temporary/screen-duplicate.tsv" screen-duplicate

build_occasion() {
  output=$1 occasion=$2
  printf '%b\n' "$occasion_header" > "$output"
  for geometry in 4096 16384; do
    for recipe in dense padded; do
      if [ "$geometry:$recipe" = 4096:dense ]; then time=1000
      elif [ "$geometry:$recipe" = 4096:padded ]; then time=800
      elif [ "$geometry:$recipe" = 16384:dense ]; then time=4000
      else time=3200
      fi
      for round in 1 2; do
        if [ "$round" -eq 1 ]; then pairs='1 2 3'; else pairs='16 17 18'; fi
        for pair in $pairs; do
          if [ $((pair % 2)) -eq 1 ]; then position=AB; else position=BA; fi
          for side in A B; do
            side_time=$time
            [ "$side" = B ] && side_time=$((time + 5))
            printf '%s\t%s\t%s\t%s\t%s\t%s\t0\t3000000\t3000000\t' \
              "$occasion" "$geometry" "$round" "$pair" "$position" "$side" >> "$output"
            emit_metrics "$output" "$geometry" "$recipe" "$side_time" 0 0 24000000
          done
        done
      done
    done
  done
}

run_occasion() {
  input=$1 stem=$2 occasion=$3
  COMPILED_MOTIF_HOST_QUALIFICATION_TEST_SAMPLES=3 \
    "$occasion_analyzer" "$input" "$temporary/$stem-summary.tsv" \
      "$temporary/$stem-comparisons.tsv" "$temporary/$stem-assessment.tsv" \
      "$occasion"
}

valid1=$temporary/valid1.tsv
valid2=$temporary/valid2.tsv
build_occasion "$valid1" 1
build_occasion "$valid2" 2
run_occasion "$valid1" valid1 1
run_occasion "$valid2" valid2 2
grep -q '^decision[[:space:]]*qualify$' "$temporary/valid1-assessment.tsv"

awk -F '\t' -v OFS='\t' 'NR == 2 {$42 = 1} {print}' \
  "$valid1" > "$temporary/occasion-copy.tsv"
expect_status 4 run_occasion "$temporary/occasion-copy.tsv" occasion-copy 1
awk -F '\t' -v OFS='\t' '$2 == 4096 && $11 == "dense" && $6 == "A" {$16 = $15 * 1100} {print}' \
  "$valid1" > "$temporary/occasion-identity.tsv"
expect_status 4 run_occasion "$temporary/occasion-identity.tsv" occasion-identity 1
awk -F '\t' -v OFS='\t' '$2 == 4096 && $11 == "dense" && $6 == "A" && $3 == 2 {$16 = int($16 * 1.06)} {print}' \
  "$valid1" > "$temporary/occasion-drift.tsv"
expect_status 4 run_occasion "$temporary/occasion-drift.tsv" occasion-drift 1
awk -F '\t' -v OFS='\t' '
  $2 == 4096 && $11 == "dense" && $6 == "A" && $3 == 1 && $4 == 1 {$16 = int($16 * 0.8)}
  $2 == 4096 && $11 == "dense" && $6 == "A" && $3 == 1 && $4 == 3 {$16 = int($16 * 1.2)}
  {print}
' "$valid1" > "$temporary/occasion-noise.tsv"
expect_status 4 run_occasion "$temporary/occasion-noise.tsv" occasion-noise 1
awk -F '\t' -v OFS='\t' 'NR == 2 {$52 = 2} {print}' \
  "$valid1" > "$temporary/occasion-scheduler.tsv"
expect_status 4 run_occasion "$temporary/occasion-scheduler.tsv" occasion-scheduler 1
awk -F '\t' -v OFS='\t' '
  $2 == 4096 && $11 == "dense" && $6 == "A" && $3 == 1 && $4 == 1 {$53 = int($53 * 0.5)}
  $2 == 4096 && $11 == "dense" && $6 == "A" && $3 == 1 && $4 == 3 {$53 = int($53 * 1.5)}
  {print}
' \
  "$valid1" > "$temporary/occasion-calibration.tsv"
expect_status 4 run_occasion "$temporary/occasion-calibration.tsv" occasion-calibration 1
awk -F '\t' -v OFS='\t' 'NR == 2 {$49 = 9} {print}' \
  "$valid1" > "$temporary/occasion-cpu.tsv"
expect_status 5 run_occasion "$temporary/occasion-cpu.tsv" occasion-cpu 1
awk -F '\t' -v OFS='\t' 'NR == 2 {$8 = 0} {print}' \
  "$valid1" > "$temporary/occasion-frequency.tsv"
expect_status 5 run_occasion "$temporary/occasion-frequency.tsv" occasion-frequency 1
awk -F '\t' -v OFS='\t' 'NR == 2 {$16 = 1} {print}' \
  "$valid1" > "$temporary/occasion-short.tsv"
expect_status 5 run_occasion "$temporary/occasion-short.tsv" occasion-short 1
sed '$d' "$valid1" > "$temporary/occasion-missing.tsv"
expect_status 5 run_occasion "$temporary/occasion-missing.tsv" occasion-missing 1
cp "$valid1" "$temporary/occasion-duplicate.tsv"
sed -n '2p' "$valid1" >> "$temporary/occasion-duplicate.tsv"
expect_status 3 run_occasion "$temporary/occasion-duplicate.tsv" occasion-duplicate 1
printf 'bad\theader\n' > "$temporary/occasion-header.tsv"
expect_status 3 run_occasion "$temporary/occasion-header.tsv" occasion-header 1

write_manifest() {
  output=$1 occasion=$2 cpu=$3
  {
    printf 'metric\tvalue\n'
    printf 'schema\tcompiled-motif-host-qualification-manifest-v1\n'
    printf 'occasion\t%s\n' "$occasion"
    printf 'source_bundle_sha256\tbundle\n'
    printf 'cpu\t%s\n' "$cpu"
    printf 'boot_id\tboot\n'
    printf 'inventory_manifest_sha256\tinventory\n'
    printf 'screen_manifest_sha256\tscreen\n'
    printf 'generations_per_observation\t524288\n'
    printf 'pair_count\t30\n'
    printf 'round_count\t2\n'
    printf 'pairs_per_round\t15\n'
    printf 'warmups_per_command_per_round\t1\n'
    printf 'frequency_driver\tamd-pstate-epp\n'
    printf 'frequency_governor\tpowersave\n'
    printf 'energy_performance_preference\tbalance_performance\n'
    printf 'frozen_4k_sha256\thash4\n'
    printf 'rebuilt_4k_sha256\thash4\n'
    printf 'frozen_16k_sha256\thash16\n'
    printf 'rebuilt_16k_sha256\thash16\n'
    printf 'analyzer_sha256\tanalyzer\n'
    printf 'runner_sha256\trunner\n'
    printf 'candidate_header_absent\tyes\n'
  } > "$output"
}

manifest1=$temporary/manifest1.tsv
manifest2=$temporary/manifest2.tsv
write_manifest "$manifest1" 1 0
write_manifest "$manifest2" 2 0

run_cross() {
  summary_one=$1 assessment_one=$2 manifest_one=$3
  summary_two=$4 assessment_two=$5 manifest_two=$6 stem=$7
  COMPILED_MOTIF_HOST_OCCASIONS_TEST_SAMPLES=6 \
    "$cross_analyzer" "$summary_one" "$assessment_one" "$manifest_one" \
      "$summary_two" "$assessment_two" "$manifest_two" \
      "$temporary/$stem-comparisons.tsv" "$temporary/$stem-assessment.tsv"
}

run_cross "$temporary/valid1-summary.tsv" "$temporary/valid1-assessment.tsv" "$manifest1" \
  "$temporary/valid2-summary.tsv" "$temporary/valid2-assessment.tsv" "$manifest2" valid-cross
grep -q '^decision[[:space:]]*qualify$' "$temporary/valid-cross-assessment.tsv"

awk -F '\t' -v OFS='\t' 'NR == 2 {$6 *= 1.06} {print}' \
  "$temporary/valid2-summary.tsv" > "$temporary/cross-drift-summary.tsv"
expect_status 4 run_cross "$temporary/valid1-summary.tsv" "$temporary/valid1-assessment.tsv" "$manifest1" \
  "$temporary/cross-drift-summary.tsv" "$temporary/valid2-assessment.tsv" "$manifest2" cross-drift
awk -F '\t' -v OFS='\t' 'NR == 2 {$15 *= 1.02} {print}' \
  "$temporary/valid2-summary.tsv" > "$temporary/cross-calibration-summary.tsv"
expect_status 4 run_cross "$temporary/valid1-summary.tsv" "$temporary/valid1-assessment.tsv" "$manifest1" \
  "$temporary/cross-calibration-summary.tsv" "$temporary/valid2-assessment.tsv" "$manifest2" cross-calibration
write_manifest "$temporary/manifest2-cpu.tsv" 2 1
expect_status 4 run_cross "$temporary/valid1-summary.tsv" "$temporary/valid1-assessment.tsv" "$manifest1" \
  "$temporary/valid2-summary.tsv" "$temporary/valid2-assessment.tsv" "$temporary/manifest2-cpu.tsv" cross-identity
awk -F '\t' -v OFS='\t' '$1 == "decision" {$2 = "stop"} {print}' \
  "$temporary/valid2-assessment.tsv" > "$temporary/prior2-assessment.tsv"
expect_status 4 run_cross "$temporary/valid1-summary.tsv" "$temporary/valid1-assessment.tsv" "$manifest1" \
  "$temporary/valid2-summary.tsv" "$temporary/prior2-assessment.tsv" "$manifest2" cross-prior
sed '$d' "$temporary/valid2-summary.tsv" > "$temporary/cross-missing-summary.tsv"
expect_status 3 run_cross "$temporary/valid1-summary.tsv" "$temporary/valid1-assessment.tsv" "$manifest1" \
  "$temporary/cross-missing-summary.tsv" "$temporary/valid2-assessment.tsv" "$manifest2" cross-missing

echo "compiled motif host-qualification analyzer tests passed"
