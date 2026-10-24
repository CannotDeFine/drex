add_library(drex_diagnostic_text
    diagnostic_text.cc
)
target_include_directories(drex_diagnostic_text
    PUBLIC
        "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(drex_diagnostic_text
    PUBLIC
        drex::project_options
    PRIVATE
        drex::project_warnings
)
drex_enable_static_analysis(drex_diagnostic_text)

add_library(drex::diagnostic_text ALIAS drex_diagnostic_text)

add_library(drex_runtime_log
    runtime_log.cc
)
target_include_directories(drex_runtime_log
    PUBLIC
        "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(drex_runtime_log
    PUBLIC
        drex::project_options
    PRIVATE
        drex::project_warnings
        drex::diagnostic_text
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(drex_runtime_log)

add_library(drex::runtime_log ALIAS drex_runtime_log)

add_library(drex_rpc_transport rpc_transport.cc)
target_include_directories(drex_rpc_transport PUBLIC "${PROJECT_SOURCE_DIR}")
target_link_libraries(drex_rpc_transport
    PUBLIC drex::project_options project_paths
    PRIVATE drex::project_warnings ${BRPC_LIB} ${BRPC_DEPS} ${ABSL_LIBRARIES})
target_compile_definitions(drex_rpc_transport PRIVATE DREX_HAS_RDMA=$<BOOL:${DREX_ENABLE_RDMA}>)
if(DREX_ENABLE_RDMA)
    target_include_directories(drex_rpc_transport SYSTEM PRIVATE "${DREX_IBVERBS_INCLUDE_DIR}")
endif()
drex_enable_static_analysis(drex_rpc_transport)
add_library(drex::rpc_transport ALIAS drex_rpc_transport)
