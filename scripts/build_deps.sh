#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DREX_THIRD_PARTY_DIR="$DREX_ROOT/3rdparty"
DREX_DEPS_BUILD_DIR="$DREX_THIRD_PARTY_DIR/build"
DREX_DEPS_PREFIX="$(
    realpath -m -- \
        "${RPC_THIRD_PARTY_PREFIX:-$DREX_THIRD_PARTY_DIR/install}"
)"
DREX_JOBS="${DREX_JOBS:-$(nproc)}"
DREX_CMAKE_POLICY_VERSION_MINIMUM="${DREX_CMAKE_POLICY_VERSION_MINIMUM:-3.5}"
readonly DREX_ROOT DREX_THIRD_PARTY_DIR DREX_DEPS_BUILD_DIR
readonly DREX_DEPS_PREFIX DREX_JOBS DREX_CMAKE_POLICY_VERSION_MINIMUM

# shellcheck source=scripts/lib/console.sh
source "$DREX_ROOT/scripts/lib/console.sh"

DREX_WITH_XSCHED=false
DREX_XSCHED_ONLY=false
DREX_WITH_RDMA=OFF
for argument in "$@"; do
    case "$argument" in
    --with-xsched=cuda) DREX_WITH_XSCHED=true ;;
    --xsched-only) DREX_XSCHED_ONLY=true ;;
    --with-rdma) DREX_WITH_RDMA=ON ;;
    --help)
        printf '%s\n' \
            'Usage: scripts/build_deps.sh [--with-rdma] [--with-xsched=cuda] [--xsched-only]' \
            'Build pinned dependencies; --xsched-only skips the bRPC toolchain.' \
            'XSched requires a C++20 compiler and CUDA Toolkit.'
        exit 0
        ;;
    *) drex_ui_error "unknown argument: $argument"; exit 2 ;;
    esac
done
if $DREX_XSCHED_ONLY && ! $DREX_WITH_XSCHED; then
    drex_ui_error '--xsched-only requires --with-xsched=cuda'
    exit 2
fi
if $DREX_XSCHED_ONLY && [[ "$DREX_WITH_RDMA" == ON ]]; then
    drex_ui_error '--with-rdma cannot be combined with --xsched-only'
    exit 2
fi

if [[ ! "$DREX_JOBS" =~ ^[1-9][0-9]*$ ]]; then
    drex_ui_error "DREX_JOBS must be a positive integer"
    exit 2
fi
case "$DREX_DEPS_PREFIX" in
/ | "$DREX_ROOT" | "$DREX_THIRD_PARTY_DIR" | "$DREX_DEPS_BUILD_DIR" | \
    "$DREX_THIRD_PARTY_DIR/protobuf" | "$DREX_THIRD_PARTY_DIR/protobuf/"* | \
    "$DREX_THIRD_PARTY_DIR/brpc" | "$DREX_THIRD_PARTY_DIR/brpc/"*)
    drex_ui_error \
        "RPC_THIRD_PARTY_PREFIX must be an isolated absolute install directory"
    exit 2
    ;;
esac

require_dir() {
    local path="$1"
    local hint="$2"
    if [[ ! -d "$path" || ! -f "$path/CMakeLists.txt" ]]; then
        echo "Missing dependency source: $path"
        echo "$hint"
        exit 1
    fi
}

verify_dependency_lock() {
    local lock_file="$DREX_ROOT/cmake/dependencies.lock"
    if [[ ! -r "$lock_file" ]]; then
        drex_ui_error "dependency lock file is not readable: $lock_file"
        exit 1
    fi

    local expected
    expected="$(awk '
        /^[[:space:]]*#/ || /^[[:space:]]*$/ { next }
        NF != 2 { exit 1 }
        { print $1 " " $2 }
    ' "$lock_file" | sort)"
    if [[ -z "$expected" ]]; then
        drex_ui_error "dependency lock file contains no revisions"
        exit 1
    fi

    local actual
    actual="$(
        git -C "$DREX_ROOT" submodule status --recursive \
            3rdparty/protobuf 3rdparty/brpc |
            awk '{ revision = $1; sub(/^[+-]/, "", revision); print $2 " " revision }' |
            sort
    )"
    if [[ "$actual" != "$expected" ]]; then
        drex_ui_error "dependency revisions differ from cmake/dependencies.lock"
        diff -u <(printf '%s\n' "$expected") <(printf '%s\n' "$actual") >&2 || true
        exit 1
    fi
}

configure_build_install() {
    local name="$1"
    local src_dir="$2"
    shift 2
    local build_subdir="$DREX_DEPS_BUILD_DIR/$name"
    drex_ui_section "DEPENDENCY" "$name"
    drex_ui_run cmake -S "$src_dir" -B "$build_subdir" \
        -DCMAKE_POLICY_VERSION_MINIMUM="$DREX_CMAKE_POLICY_VERSION_MINIMUM" \
        "$@"
    drex_ui_run cmake --build "$build_subdir" --parallel "$DREX_JOBS"
    drex_ui_run cmake --install "$build_subdir"
    drex_ui_pass
}

drex_ui_enable_error_trap
drex_ui_banner "DEPENDENCY BOOTSTRAP" "Pinned Runtime Dependencies"

build_xsched() {
    drex_ui_section "DEPENDENCY" "XSched CUDA runtime"
    drex_ui_run python3 "$DREX_ROOT/scripts/lib/build_xsched.py" \
        --root "$DREX_ROOT" --prefix "$DREX_DEPS_PREFIX" --jobs "$DREX_JOBS"
    drex_ui_pass
}

if $DREX_XSCHED_ONLY; then
    build_xsched
    drex_ui_complete "READY" "Pinned XSched runtime installed successfully."
    exit 0
fi

drex_ui_section "WORKSPACE" "prepare isolated prefix"
mkdir -p "$DREX_DEPS_BUILD_DIR" "$DREX_DEPS_PREFIX"

require_dir "$DREX_THIRD_PARTY_DIR/protobuf" \
    "Run: git submodule update --init --recursive"
require_dir "$DREX_THIRD_PARTY_DIR/brpc" \
    "Run: git submodule update --init --recursive"
verify_dependency_lock
drex_ui_pass

drex_ui_section "SOURCE" "initialize pinned Abseil"
# The verified direct checkouts may contain a pending gitlink upgrade. Do not
# reset them to the superproject index after verifying the dependency lock.
drex_ui_run git -C "$DREX_THIRD_PARTY_DIR/protobuf" \
    submodule update --init third_party/abseil-cpp
verify_dependency_lock
drex_ui_pass

export PATH="$DREX_DEPS_PREFIX/bin:$PATH"
if [[ -n "${LD_LIBRARY_PATH:-}" ]]; then
    export LD_LIBRARY_PATH="${DREX_DEPS_PREFIX}/lib:${DREX_DEPS_PREFIX}/lib64:${LD_LIBRARY_PATH}"
else
    export LD_LIBRARY_PATH="${DREX_DEPS_PREFIX}/lib:${DREX_DEPS_PREFIX}/lib64"
fi

configure_build_install \
    absl \
    "$DREX_THIRD_PARTY_DIR/protobuf/third_party/abseil-cpp" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_STANDARD=17 \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DBUILD_SHARED_LIBS=ON \
    -DABSL_PROPAGATE_CXX_STD=ON \
    "-DCMAKE_INSTALL_RPATH=\$ORIGIN" \
    -DCMAKE_INSTALL_PREFIX="$DREX_DEPS_PREFIX"

configure_build_install \
    protobuf \
    "$DREX_THIRD_PARTY_DIR/protobuf" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_STANDARD=17 \
    -DCMAKE_INSTALL_PREFIX="$DREX_DEPS_PREFIX" \
    -Dprotobuf_ABSL_PROVIDER=package \
    -DBUILD_SHARED_LIBS=ON \
    -Dprotobuf_BUILD_TESTS=OFF \
    -DCMAKE_PREFIX_PATH="$DREX_DEPS_PREFIX"

# bRPC still relies on a few system libraries such as OpenSSL, gflags, and leveldb.
# The protobuf-related paths are pinned to the private prefix so we do not accidentally mix versions.
configure_build_install \
    brpc \
    "$DREX_THIRD_PARTY_DIR/brpc" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_STANDARD=17 \
    -DCMAKE_INSTALL_PREFIX="$DREX_DEPS_PREFIX" \
    -DCMAKE_PREFIX_PATH="$DREX_DEPS_PREFIX" \
    -DWITH_RDMA="$DREX_WITH_RDMA" \
    -DProtobuf_DIR="$DREX_DEPS_PREFIX/lib/cmake/protobuf" \
    -DProtobuf_INCLUDE_DIR="$DREX_DEPS_PREFIX/include" \
    -DProtobuf_LIBRARIES="$DREX_DEPS_PREFIX/lib/libprotobuf.so" \
    -DProtobuf_PROTOC_EXECUTABLE="$DREX_DEPS_PREFIX/bin/protoc"

if $DREX_WITH_XSCHED; then
    build_xsched
fi

drex_ui_note "PREFIX" "$DREX_DEPS_PREFIX"
drex_ui_complete "READY" "Pinned dependencies installed successfully."
