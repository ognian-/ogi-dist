#!/bin/sh
set -eu

if [ "$#" -lt 1 ]; then
  echo "usage: $0 RUNTIME_DOCUMENTATION_COMMAND [ARG ...]" >&2
  exit 64
fi

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
work_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-runtime-doc.XXXXXX")
trap 'rm -rf "$work_dir"' EXIT HUP INT TERM

"$@" --emit-tsv > "$work_dir/witness.tsv"
awk -f "$script_dir/validate_runtime_documentation.awk" \
  "$work_dir/witness.tsv"

# Keep the validator mutation-sensitive: witnesses that lie about alignment,
# total bytes, or summed capacity must never satisfy the formula gate.
for mutation in scratch_offset backing_bytes metadata_bytes virtual_bytes \
    committed_bytes stack_bytes object_count slot_count internal_handles \
    external_admissions live_capacity; do
  case "$mutation" in
    scratch_offset) field=8 ;;
    backing_bytes) field=12 ;;
    metadata_bytes) field=13 ;;
    virtual_bytes) field=14 ;;
    committed_bytes) field=15 ;;
    stack_bytes) field=16 ;;
    object_count) field=17 ;;
    slot_count) field=18 ;;
    internal_handles) field=19 ;;
    external_admissions) field=20 ;;
    live_capacity) field=22 ;;
  esac
  awk -v field="$field" 'BEGIN { FS = OFS = "\t" }
    NR == 2 { $field = $field + 1 } { print }' \
    "$work_dir/witness.tsv" > "$work_dir/mutated.tsv"
  if awk -f "$script_dir/validate_runtime_documentation.awk" \
      "$work_dir/mutated.tsv" >/dev/null 2>&1; then
    echo "runtime documentation validator accepted $mutation mutation" >&2
    exit 1
  fi
done
