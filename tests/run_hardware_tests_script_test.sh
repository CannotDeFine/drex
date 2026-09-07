#!/usr/bin/env bash
set -euo pipefail

if (($# != 1)); then
    echo "Usage: $0 <hardware-test-script>" >&2
    exit 2
fi

readonly hardware_test_script="$1"
test_directory="$(mktemp -d /tmp/drex-hardware-test-script.XXXXXX)"

cleanup() {
    if [[ "$test_directory" == /tmp/drex-hardware-test-script.* &&
        -d "$test_directory" ]]; then
        rm -rf -- "$test_directory"
    fi
}
trap cleanup EXIT

mkdir -p "$test_directory/bin" "$test_directory/build"
printf '%s\n' \
    '#!/usr/bin/env bash' \
    "case \"\${DREX_HARDWARE_TEST_RESULT:-pass}\" in" \
    'pass)' \
    "    printf '100%% tests passed, 0 tests failed out of 1\\n'" \
    '    ;;' \
    'skip)' \
    "    printf '1/1 Test #1: gpu_test ...***Skipped\\n'" \
    "    printf 'The following tests did not run:\\n'" \
    '    ;;' \
    'fail)' \
    "    printf '0%% tests passed, 1 tests failed out of 1\\n'" \
    '    exit 8' \
    '    ;;' \
    '*)' \
    '    exit 2' \
    '    ;;' \
    'esac' >"$test_directory/bin/ctest"
chmod +x "$test_directory/bin/ctest"

PATH="$test_directory/bin:$PATH" DREX_HARDWARE_TEST_RESULT=pass \
    "$hardware_test_script" --build-dir "$test_directory/build" >/dev/null

set +e
PATH="$test_directory/bin:$PATH" DREX_HARDWARE_TEST_RESULT=skip \
    "$hardware_test_script" --build-dir "$test_directory/build" >/dev/null 2>&1
skip_status=$?
PATH="$test_directory/bin:$PATH" DREX_HARDWARE_TEST_RESULT=fail \
    "$hardware_test_script" --build-dir "$test_directory/build" >/dev/null 2>&1
failure_status=$?
set -e

if ((skip_status == 0 || failure_status == 0)); then
    echo "hardware test script accepted a skipped or failed test" >&2
    exit 1
fi
