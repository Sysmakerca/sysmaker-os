#!/usr/bin/env bash
# Builds SysMaker OS for this computer and runs its unit tests.
#   ports/host/run_tests.sh              all tests
#   ports/host/run_tests.sh provision    the tests whose name has "provision"
#   SANITIZE=1 ports/host/run_tests.sh   with AddressSanitizer and UBSan
#   SYSMAKER_TEST_LOG=1 ...              the OS's log lines on the screen too
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
build="$root/build-host"
sanitize=OFF
if [ "${SANITIZE:-}" = 1 ]; then
    build="$root/build-host-sanitize"
    sanitize=ON
fi
generator=()
if command -v ninja >/dev/null 2>&1; then
    generator=(-G Ninja)
fi
cmake -S "$here" -B "$build" "${generator[@]}" -DSYSMAKER_SANITIZE="$sanitize" >/dev/null
cmake --build "$build" -j"$(nproc 2>/dev/null || echo 4)"
"$build/sysmaker-tests" "$@"
# The manifest tool's tests (all of them, whatever the filter).
if [ $# -eq 0 ] && command -v python3 >/dev/null 2>&1; then
    python3 "$here/tests/manifest_test.py"
fi
