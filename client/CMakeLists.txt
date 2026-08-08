add_library(drex_client_runtime STATIC
    client_logging.cc
    client_api.cc
)
target_include_directories(drex_client_runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(drex_client_runtime
    PUBLIC
        project_options
        remote_service_proto
        spdlog::spdlog_header_only
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
    PRIVATE
        project_warnings
)
drex_enable_static_analysis(drex_client_runtime)

add_executable(remote_client
    client.cc
)
target_include_directories(remote_client PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(remote_client
    PRIVATE
        project_options
        project_warnings
        project_paths
        drex_client_runtime
)
drex_enable_static_analysis(remote_client)

add_executable(resource_client
    resource_client.cc
)
target_include_directories(resource_client PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(resource_client
    PRIVATE
        project_options
        project_warnings
        project_paths
        resource_control_proto
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(resource_client)

add_executable(integrated_client
    integrated_client.cc
)
target_include_directories(integrated_client PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(integrated_client
    PRIVATE
        project_options
        project_warnings
        project_paths
        drex_client_runtime
        resource_control_proto
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(integrated_client)
