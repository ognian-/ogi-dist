#!/usr/bin/env sh
set -eu

# The data-segment limit is a Linuxulator containment workaround. Native
# sanitizer runtimes reserve multi-terabyte shadow mappings and fail at startup
# if this limit is applied on a Linux kernel.
if [ "$(uname -s)" != "Linux" ]; then
  ulimit -d 1048576
fi

if [ "${OGI_SANITIZER_EFFECTIVE:-}" = "asan" ]; then
  if [ "${ASAN_OPTIONS+x}" = "x" ] && [ -n "${ASAN_OPTIONS}" ]; then
    ASAN_OPTIONS="${ASAN_OPTIONS}:detect_leaks=0"
  else
    ASAN_OPTIONS="detect_leaks=0"
  fi
  export ASAN_OPTIONS
fi

exec "$@"
