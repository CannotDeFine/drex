add_library(drex_client_control
    client_command.cc
    controller_client.cc
)
target_include_directories(drex_client_control
    PUBLIC
        "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(drex_client_control
    PUBLIC
        drex::project_options
        drex_control_v1_proto
    PRIVATE
        drex::project_warnings
        drex::diagnostic_text
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(drex_client_control)

add_library(drex::client_control ALIAS drex_client_control)

add_executable(drex_client
    client_main.cc
)
set_target_properties(drex_client PROPERTIES OUTPUT_NAME "drex-client")
target_link_libraries(drex_client
    PRIVATE
        drex::project_options
        drex::project_warnings
        drex::client_control
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(drex_client)
