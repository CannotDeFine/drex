include_guard(GLOBAL)

option(DREX_ENABLE_RDMA "Enable optional bRPC RDMA transport (requires RDMA-enabled bRPC 1.18+)" OFF)

if(DREX_ENABLE_RDMA)
    find_path(DREX_IBVERBS_INCLUDE_DIR infiniband/verbs.h REQUIRED)
    find_library(DREX_IBVERBS_LIBRARY NAMES ibverbs REQUIRED)
    get_filename_component(_drex_brpc_libdir "${BRPC_LIB}" DIRECTORY)
    set(_drex_brpc_pc "${_drex_brpc_libdir}/pkgconfig/brpc.pc")
    if(NOT EXISTS "${_drex_brpc_pc}")
        message(FATAL_ERROR "RDMA requires brpc.pc next to the selected bRPC library; rebuild pinned dependencies with --with-rdma")
    endif()
    file(STRINGS "${_drex_brpc_pc}" _drex_brpc_version REGEX "^Version: *[0-9]+\\.[0-9]+\\.[0-9]+")
    string(REGEX REPLACE "^Version: *" "" _drex_brpc_version "${_drex_brpc_version}")
    if(NOT _drex_brpc_version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$" OR _drex_brpc_version VERSION_LESS "1.18.0")
        message(FATAL_ERROR "RDMA requires bRPC 1.18.0 or newer; the selected prefix reports '${_drex_brpc_version}'")
    endif()

    list(APPEND BRPC_DEPS "${DREX_IBVERBS_LIBRARY}")
    include(CheckCXXSourceCompiles)
    include(CMakePushCheckState)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_INCLUDES
        "${BRPC_INCLUDE_PATH}"
        "${GFLAGS_INCLUDE_PATH}"
        "${LEVELDB_INCLUDE_PATH}"
        "${RPC_THIRD_PARTY_PREFIX}/include"
        "${DREX_IBVERBS_INCLUDE_DIR}")
    set(CMAKE_REQUIRED_LIBRARIES "${BRPC_LIB}" ${BRPC_DEPS} ${ABSL_LIBRARIES})
    set(CMAKE_REQUIRED_DEFINITIONS -DBRPC_WITH_RDMA=1)
    # Do not cache a result across dependency rebuilds at the same prefix.
    unset(DREX_BRPC_RDMA_LINKS CACHE)
    check_cxx_source_compiles("
        #include <brpc/channel.h>
        #include <brpc/server.h>
        #include <brpc/rdma/rdma_helper.h>
        int main() {
            brpc::ChannelOptions channel;
            brpc::ServerOptions server;
            channel.socket_mode = brpc::SOCKET_MODE_RDMA;
            server.socket_mode = brpc::SOCKET_MODE_RDMA;
            return brpc::rdma::IsRdmaAvailable() ? 0 : 1;
        }" DREX_BRPC_RDMA_LINKS)
    cmake_pop_check_state()
    if(NOT DREX_BRPC_RDMA_LINKS)
        message(FATAL_ERROR "Selected bRPC headers/library do not provide RDMA; build dependencies with --with-rdma and use their matching prefix")
    endif()
    message(STATUS "DReX RPC: TCP and optional RDMA (runtime default: TCP)")
else()
    message(STATUS "DReX RPC: TCP only")
endif()
