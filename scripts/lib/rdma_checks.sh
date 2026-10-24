#!/usr/bin/env bash

# Called by the unified check entrypoint with console.sh already loaded.
drex_check_rdma_build() {
    local repository_root="$1"
    local build_directory="$2"
    local jobs="$3"
    local cache="$build_directory/CMakeCache.txt"

    if [[ ! -f "$cache" ]] ||
        ! grep -Fxq 'DREX_ENABLE_RDMA:BOOL=ON' "$cache" ||
        ! grep -Fxq "CMAKE_HOME_DIRECTORY:INTERNAL=$repository_root" "$cache"; then
        drex_ui_error 'DREX_RDMA_BUILD_DIR must be a preconfigured RDMA build for this checkout'
        return 2
    fi

    # A release build may have disabled tests. The development gate must not.
    drex_ui_run cmake -S "$repository_root" -B "$build_directory" \
        -DBUILD_TESTING=ON || return "$?"
    drex_ui_run cmake --build "$build_directory" --parallel "$jobs" || return "$?"
    drex_ui_run ctest --test-dir "$build_directory" --output-on-failure \
        --no-tests=error || return "$?"
}
