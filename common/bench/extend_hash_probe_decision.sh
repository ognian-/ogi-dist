#!/bin/sh

set -eu

if [ "$#" -lt 4 ] || [ "$#" -gt 5 ]; then
  echo "usage: $0 SCALAR_BINARY GROUPED_BINARY INPUT OUTPUT [CPU]" >&2
  exit 2
fi

scalar_binary=$1
grouped_binary=$2
input=$3
output=$4
cpu=${5:-0}

if [ ! -x "$scalar_binary" ] || [ ! -x "$grouped_binary" ]; then
  echo "both benchmark binaries must exist and be executable" >&2
  exit 2
fi
if [ ! -f "$input" ]; then
  echo "the 15-pair input artifact does not exist" >&2
  exit 2
fi

temporary=$(mktemp "${output}.tmp.XXXXXX")
trap 'rm -f "$temporary"' EXIT HUP INT TERM
cp "$input" "$temporary"

LC_ALL=C
export LC_ALL

emit_row() {
  run=$1
  variant=$2
  mode=$3
  capacity=$4
  binary=$5
  echo "phase21-extension: run=$run variant=$variant mode=$mode capacity=$capacity" >&2
  row=$(taskset -c "$cpu" "$binary" "$mode" "--capacity=$capacity" |
    tail -n 1)
  printf '%s\t%s\t%s\t%s\n' "$run" "$variant" "$mode" "$row" \
    >>"$temporary"
}

extend_tuple() {
  mode=$1
  capacity=$2

  taskset -c "$cpu" "$scalar_binary" "$mode" "--capacity=$capacity" \
    >/dev/null
  taskset -c "$cpu" "$grouped_binary" "$mode" "--capacity=$capacity" \
    >/dev/null

  run=16
  while [ "$run" -le 30 ]; do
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

# Selected mechanically from the frozen rule after the 15-pair audit:
# |median delta| > 3% or either MAD/median > 3%.
for capacity in 16 64 256 65536 262144; do
  extend_tuple lookup-hit "$capacity"
done
for capacity in 16384 65536 262144; do
  extend_tuple lookup-miss "$capacity"
done
for capacity in 16384 65536 262144; do
  extend_tuple erase "$capacity"
done
for capacity in 262144 1048576 4194304; do
  extend_tuple cold-lookup "$capacity"
done

mv "$temporary" "$output"
trap - EXIT HUP INT TERM
