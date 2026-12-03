#!/bin/sh
set -eu

: "${OGI_CDRA_ABANDON_BASELINE_ACTUAL:?missing baseline actual binary}"
: "${OGI_CDRA_ABANDON_BASELINE_GUARD:?missing baseline guard binary}"

case "${1:-}" in
  live_baseline)
    exec "$OGI_CDRA_ABANDON_BASELINE_GUARD" "$@"
    ;;
  *)
    exec "$OGI_CDRA_ABANDON_BASELINE_ACTUAL" "$@"
    ;;
esac
