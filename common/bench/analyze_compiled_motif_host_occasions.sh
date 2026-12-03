#!/bin/sh
set -eu

if [ "$#" -ne 8 ]; then
  echo "usage: $0 SUMMARY1 ASSESSMENT1 MANIFEST1 SUMMARY2 ASSESSMENT2 MANIFEST2 COMPARISONS ASSESSMENT" >&2
  exit 2
fi

summary1=$1
assessment1=$2
manifest1=$3
summary2=$4
assessment2=$5
manifest2=$6
comparisons=$7
assessment=$8
expected_samples=${COMPILED_MOTIF_HOST_OCCASIONS_TEST_SAMPLES:-30}
case "$expected_samples" in
  *[!0-9]*|'') echo "cross-occasion sample count must be an integer" >&2; exit 2 ;;
esac

for input in "$summary1" "$assessment1" "$manifest1" \
             "$summary2" "$assessment2" "$manifest2"; do
  if [ ! -f "$input" ]; then
    echo "missing cross-occasion input: $input" >&2
    exit 2
  fi
done
for output in "$comparisons" "$assessment"; do
  for input in "$summary1" "$assessment1" "$manifest1" \
               "$summary2" "$assessment2" "$manifest2"; do
    if [ "$output" = "$input" ]; then
      echo "cross-occasion outputs must not overwrite inputs" >&2
      exit 2
    fi
  done
done

metric() {
  awk -F '\t' -v key="$2" '$1 == key {print $2; ++found} END {if (found != 1) exit 1}' "$1"
}

if [ "$(sed -n '1p' "$assessment1")" != "$(printf 'metric\tvalue')" ] || \
   [ "$(sed -n '1p' "$assessment2")" != "$(printf 'metric\tvalue')" ] || \
   [ "$(sed -n '1p' "$manifest1")" != "$(printf 'metric\tvalue')" ] || \
   [ "$(sed -n '1p' "$manifest2")" != "$(printf 'metric\tvalue')" ]; then
  echo "malformed cross-occasion assessment or manifest header" >&2
  exit 3
fi
if [ "$(metric "$assessment1" occasion)" != 1 ] || \
   [ "$(metric "$assessment2" occasion)" != 2 ] || \
   [ "$(metric "$manifest1" schema)" != compiled-motif-host-qualification-manifest-v1 ] || \
   [ "$(metric "$manifest2" schema)" != compiled-motif-host-qualification-manifest-v1 ] || \
   [ "$(metric "$manifest1" occasion)" != 1 ] || \
   [ "$(metric "$manifest2" occasion)" != 2 ]; then
  echo "cross-occasion identity fields are malformed" >&2
  exit 3
fi

decision1=$(metric "$assessment1" decision)
decision2=$(metric "$assessment2" decision)
manifest_identity=pass
for key in source_bundle_sha256 cpu boot_id inventory_manifest_sha256 \
           screen_manifest_sha256 generations_per_observation pair_count \
           round_count pairs_per_round warmups_per_command_per_round \
           frequency_driver frequency_governor energy_performance_preference \
           frozen_4k_sha256 rebuilt_4k_sha256 frozen_16k_sha256 \
           rebuilt_16k_sha256 analyzer_sha256 runner_sha256 \
           candidate_header_absent; do
  value1=$(metric "$manifest1" "$key")
  value2=$(metric "$manifest2" "$key")
  if [ "$value1" != "$value2" ]; then
    manifest_identity=fail
  fi
done

awk -F '\t' -v OFS='\t' -v first="$summary1" -v second="$summary2" \
  -v comparisons="$comparisons" -v assessment="$assessment" \
  -v decision1="$decision1" -v decision2="$decision2" \
  -v manifest_identity="$manifest_identity" \
  -v expected_samples="$expected_samples" '
function abs(value) { return value < 0 ? -value : value }
function key(geometry, recipe, side) { return geometry "|" recipe "|" side }
FNR == 1 {
  expected = "occasion\tgeometry\tside\trecipe\tsamples\t" \
    "median_ns_per_phase\tp95_ns_per_phase\tmad_ns_per_phase\t" \
    "noise_percent\tround1_median_ns_per_phase\tround1_noise_percent\t" \
    "round2_median_ns_per_phase\tround2_noise_percent\tround_drift_percent\t" \
    "calibration_ticks_per_ns\tcalibration_noise_percent\t" \
    "max_round_calibration_noise_percent\tcalibration_round_drift_percent\t" \
    "frequency_min_khz\tfrequency_max_khz\tminimum_elapsed_ns\t" \
    "voluntary_context_switches\tround1_involuntary_samples\t" \
    "round2_involuntary_samples\tmax_involuntary_context_switches\t" \
    "operations\tobject_count\trequired_bytes\tchecksum\tstatus"
  if ($0 != expected) {
    print "unexpected host-qualification summary header: " FILENAME > "/dev/stderr"
    fatal = 1
    exit 3
  }
  next
}
{
  expected_occasion = FILENAME == first ? 1 : 2
  if (NF != 30 || $1 + 0 != expected_occasion || \
      ($2 + 0 != 4096 && $2 + 0 != 16384) || \
      ($3 != "A" && $3 != "B") || \
      ($4 != "dense" && $4 != "padded") || $5 + 0 != expected_samples || \
      $6 + 0 <= 0 || $15 + 0 <= 0) {
    print "invalid host-qualification summary row: " FILENAME ":" FNR > "/dev/stderr"
    fatal = 1
    exit 3
  }
  identity = key($2 + 0, $4, $3)
  if (expected_occasion == 1) {
    if (identity in seen1) {
      print "duplicate occasion-1 summary row" > "/dev/stderr"
      fatal = 1
      exit 3
    }
    seen1[identity] = 1
    time1[identity] = $6 + 0
    calibration1[identity] = $15 + 0
    status1[identity] = $30
    ++count1
  } else {
    if (identity in seen2) {
      print "duplicate occasion-2 summary row" > "/dev/stderr"
      fatal = 1
      exit 3
    }
    seen2[identity] = 1
    time2[identity] = $6 + 0
    calibration2[identity] = $15 + 0
    status2[identity] = $30
    ++count2
  }
}
END {
  if (fatal) exit 3
  if (count1 != 8 || count2 != 8) {
    print "incomplete cross-occasion summaries" > "/dev/stderr"
    exit 3
  }
  print "geometry", "recipe", "side", "occasion1_ns_per_phase", \
        "occasion2_ns_per_phase", "timing_drift_percent", \
        "occasion1_calibration_ticks_per_ns", \
        "occasion2_calibration_ticks_per_ns", "calibration_drift_percent", \
        "occasion1_status", "occasion2_status", "status" > comparisons
  split("4096 16384", geometries, " ")
  split("dense padded", recipes, " ")
  split("A B", sides, " ")
  for (geometry_index = 1; geometry_index <= 2; ++geometry_index) {
    for (recipe_index = 1; recipe_index <= 2; ++recipe_index) {
      for (side_index = 1; side_index <= 2; ++side_index) {
        identity = key(geometries[geometry_index], recipes[recipe_index], \
                       sides[side_index])
        if (!(identity in seen1) || !(identity in seen2)) {
          print "cross-occasion group mismatch" > "/dev/stderr"
          exit 3
        }
        mean_time = (time1[identity] + time2[identity]) / 2
        time_drift = mean_time == 0 ? 0 : \
          abs(time1[identity] - time2[identity]) * 100 / mean_time
        mean_calibration = (calibration1[identity] + calibration2[identity]) / 2
        calibration_drift = mean_calibration == 0 ? 0 : \
          abs(calibration1[identity] - calibration2[identity]) * 100 / mean_calibration
        status = "pass"
        if (status1[identity] != "pass" || status2[identity] != "pass")
          status = "prior"
        else if (time_drift > 5)
          status = "drift"
        else if (calibration_drift > 1)
          status = "calibration"
        if (status != "pass") cross_failure = 1
        if (time_drift > maximum_time_drift) maximum_time_drift = time_drift
        if (calibration_drift > maximum_calibration_drift)
          maximum_calibration_drift = calibration_drift
        print geometries[geometry_index], recipes[recipe_index], sides[side_index], \
              sprintf("%.6f", time1[identity]), sprintf("%.6f", time2[identity]), \
              sprintf("%.3f", time_drift), \
              sprintf("%.9f", calibration1[identity]), \
              sprintf("%.9f", calibration2[identity]), \
              sprintf("%.3f", calibration_drift), status1[identity], \
              status2[identity], status >> comparisons
        ++comparison_count
      }
    }
  }
  decision = "qualify"
  if (decision1 != "qualify" || decision2 != "qualify" || \
      manifest_identity != "pass" || cross_failure)
    decision = "stop"
  print "metric", "value" > assessment
  print "occasion1_decision", decision1 >> assessment
  print "occasion2_decision", decision2 >> assessment
  print "manifest_identity", manifest_identity >> assessment
  print "comparison_count", comparison_count >> assessment
  print "maximum_timing_drift_percent", sprintf("%.3f", maximum_time_drift) >> assessment
  print "maximum_calibration_drift_percent", \
        sprintf("%.3f", maximum_calibration_drift) >> assessment
  print "reproducibility", cross_failure ? "fail" : "pass" >> assessment
  print "decision", decision >> assessment
  if (decision != "qualify") exit 4
}
' "$summary1" "$summary2"
