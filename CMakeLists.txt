cmake_minimum_required(VERSION 3.22)

project(DReX VERSION 0.2.0 LANGUAGES C CXX)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(ProjectOptions)
drex_initialize_project_options()

include(cmake/Dependencies.cmake)

add_library(project_options INTERFACE)
target_compile_features(project_options INTERFACE cxx_std_17)
drex_apply_sanitizers(project_options)
add_library(drex::project_options ALIAS project_options)

add_library(project_warnings INTERFACE)
drex_apply_warnings(project_warnings)
add_library(drex::project_warnings ALIAS project_warnings)

add_library(project_paths INTERFACE)
target_include_directories(project_paths SYSTEM INTERFACE
    "${BRPC_INCLUDE_PATH}"
    "${GFLAGS_INCLUDE_PATH}"
    "${LEVELDB_INCLUDE_PATH}"
    "${RPC_THIRD_PARTY_PREFIX}/include"
)

set(BRPC_DEPS
    ${CMAKE_THREAD_LIBS_INIT}
    ${GFLAGS_LIBRARY}
    ${PROTOBUF_LIB_TARGET}
    ${LEVELDB_LIB}
    ${OPENSSL_CRYPTO_LIBRARY}
    ${OPENSSL_SSL_LIBRARY}
    dl
)

include(cmake/RpcTransport.cmake)

add_subdirectory(proto)
add_subdirectory(common)
add_subdirectory(controller)
add_subdirectory(agent)
add_subdirectory(python)
add_subdirectory(client)
add_subdirectory(compute)
add_subdirectory(application/pool_demo)

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

include(cmake/XSchedRuntime.cmake)

install(
    TARGETS
        drex_controller
        drex_agent
        drex_client
        drex_cli
        drex_compute_agent
        drex_demo_agent
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)
install(
    FILES
        README.md
        CONTRIBUTING.md
        SECURITY.md
    DESTINATION "${CMAKE_INSTALL_DOCDIR}"
)
install(
    DIRECTORY docs/
    DESTINATION "${CMAKE_INSTALL_DOCDIR}/docs"
    FILES_MATCHING PATTERN "*.md"
)
