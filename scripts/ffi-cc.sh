#!/usr/bin/env bash
# Compiler wrapper for FFI profiling builds: adds -DWM_FFI_COUNT so generated
# host field accessors tally calls. Production builds do not use this wrapper.
set -euo pipefail
real_cc=${INSTANTWM_REAL_CC:-clang}
if ! command -v "$real_cc" >/dev/null 2>&1; then
    real_cc=cc
fi
exec "$real_cc" -DWM_FFI_COUNT "$@"
