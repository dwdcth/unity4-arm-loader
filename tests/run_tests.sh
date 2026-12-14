#!/bin/sh
# run_tests.sh -- run the host unit-test suite.
#
# Individual test binaries are built by `make test`; this driver runs
# each one and asserts the exit status (the lvltime/partsim tests carry
# multiple scenarios as argv[1]).
set -u
cd "$(dirname "$0")/.."
fail=0

run() {
  name="$1"; shift
  if "./build/$name" "$@" >/dev/null 2>&1; then
    echo "PASS $name $*"
  else
    echo "FAIL $name $*"
    "./build/$name" "$@" 2>&1 | tail -5
    fail=1
  fi
}

run config_test
run fx_gate_test
run pad_input_test
run dpad_cam_test
run softfp_classify_test
run cpuinfo_test
run touch_test
run paths_test
run collider_cache_test
run prewarm_guard_test
run display_backend_test

# lvltime: scenario matrix; macOS asserts the graceful-disable path,
# Linux additionally covers the sampler.
run lvltime_test off
run lvltime_test all

# partsim: default-off silence + opt-in counting scenarios.
run partsim_test off
run partsim_test all
run partsim_test edges

exit $fail
