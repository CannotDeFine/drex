add_library(drex_controller_core
    placement_policy.cc
    resource_controller.cc
)
target_include_directories(drex_controller_core
    PUBLIC
        "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(drex_controller_core
    PUBLIC
        drex::project_options
    PRIVATE
        drex::project_warnings
)
drex_enable_static_analysis(drex_controller_core)

add_library(drex::controller_core ALIAS drex_controller_core)

add_library(drex_controller_service
    compute_relay.cc
    controller_coordinator.cc
    controller_service.cc
    node_command_queue.cc
)
target_include_directories(drex_controller_service
    PUBLIC
        "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(drex_controller_service
    PUBLIC
        drex::controller_core
        drex_control_v1_proto
        drex_compute_v1_proto
    PRIVATE
        drex::project_warnings
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(drex_controller_service)

add_library(drex::controller_service ALIAS drex_controller_service)

add_executable(drex_controller
    controller_main.cc
)
set_target_properties(drex_controller PROPERTIES OUTPUT_NAME "drex-controller")
target_link_libraries(drex_controller
    PRIVATE
        drex::project_options
        drex::project_warnings
        drex::controller_service
        drex::runtime_log
        drex::rpc_transport
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(drex_controller)
