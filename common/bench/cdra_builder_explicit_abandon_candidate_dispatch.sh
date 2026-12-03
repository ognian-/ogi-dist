#!/bin/sh
set -eu

: "${OGI_CDRA_ABANDON_CANDIDATE_ACTUAL:?missing candidate actual binary}"
: "${OGI_CDRA_ABANDON_CANDIDATE_GUARD:?missing candidate guard binary}"

case "${1:-}" in
  live_candidate)
    exec "$OGI_CDRA_ABANDON_CANDIDATE_GUARD" "$@"
    ;;
  *)
    exec "$OGI_CDRA_ABANDON_CANDIDATE_ACTUAL" "$@"
    ;;
esac
