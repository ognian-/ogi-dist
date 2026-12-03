#!/bin/sh

set -eu

if [ "$#" -lt 3 ] || [ "$#" -gt 5 ]; then
  echo "usage: $0 SCALAR_BINARY GROUPED_BINARY OUTPUT [PAIRS] [CPU]" >&2
  exit 2
fi

scalar_binary=$1
grouped_binary=$2
output=$3
pairs=${4:-15}
cpu=${5:-0}

if [ ! -x "$scalar_binary" ] || [ ! -x "$grouped_binary" ]; then
  echo "both benchmark binaries must exist and be executable" >&2
  exit 2
fi

case $pairs in
  ''|*[!0-9]*|0)
    echo "PAIRS must be a positive integer" >&2
    exit 2
    ;;
esac

temporary=$(mktemp "${output}.tmp.XXXXXX")
trap 'rm -f "$temporary"' EXIT HUP INT TERM

LC_ALL=C
export LC_ALL

printf '%s\n' \
  'run	variant	mode	schema	family	requested_capacity	live_entries	operations	elapsed_ns	ns_per_operation	final_size	actual_capacity	required_backing_bytes	map_object_bytes	checksum' \
  >"$temporary"

emit_row() {
  run=$1
  variant=$2
  mode=$3
  capacity=$4
  binary=$5
  echo "phase21: run=$run variant=$variant mode=$mode capacity=$capacity" >&2
  row=$(taskset -c "$cpu" "$binary" "$mode" "--capacity=$capacity" |
    tail -n 1)
  printf '%s\t%s\t%s\t%s\n' "$run" "$variant" "$mode" "$row" \
    >>"$temporary"
}

run_tuple() {
  mode=$1
  capacity=$2
  emit_row 0 scalar-warmup "$mode" "$capacity" "$scalar_binary"
  emit_row 0 grouped-warmup "$mode" "$capacity" "$grouped_binary"
  run=1
  while [ "$run" -le "$pairs" ]; do
    if [ $((run % 2)) -eq 1 ]; then
      emit_row "$run" scalar "$mode" "$capacity" "$scalar_binary"
      emit_row "$run" grouped "$mode" "$capacity" "$grouped_binary"
    else
      emit_row "$run" grouped "$mode" "$capacity" "$grouped_binary"
      emit_row "$run" scalar "$mode" "$capacity" "$scalar_binary"
    fi
    run=$((run + 1))
  done
}

for mode in lookup-hit lookup-miss insert erase churn adversarial; do
  for capacity in 16 64 256 16384 65536 262144; do
    run_tuple "$mode" "$capacity"
  done
done

for capacity in 262144 1048576 4194304; do
  run_tuple cold-lookup "$capacity"
done

mv "$temporary" "$output"
trap - EXIT HUP INT TERM
