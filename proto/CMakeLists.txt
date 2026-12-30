set(controller_v1_proto "${CMAKE_CURRENT_SOURCE_DIR}/drex/control/v1/controller.proto")
set(controller_v1_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/drex/control/v1")
set(controller_v1_proto_srcs "${controller_v1_generated_dir}/controller.pb.cc")
set(controller_v1_proto_hdrs "${controller_v1_generated_dir}/controller.pb.h")
add_custom_command(
    OUTPUT
        "${controller_v1_proto_srcs}"
        "${controller_v1_proto_hdrs}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${controller_v1_generated_dir}"
    COMMAND ${_PROTOBUF_PROTOC}
    ARGS --cpp_out "${CMAKE_CURRENT_BINARY_DIR}"
         -I "${CMAKE_CURRENT_SOURCE_DIR}"
         "${controller_v1_proto}"
    DEPENDS "${controller_v1_proto}"
)

add_library(drex_control_v1_proto
    ${controller_v1_proto_srcs}
    ${controller_v1_proto_hdrs}
)
target_include_directories(drex_control_v1_proto
    PUBLIC
        "${CMAKE_CURRENT_BINARY_DIR}"
)
target_link_libraries(drex_control_v1_proto
    PUBLIC
        project_options
        project_paths
        ${PROTOBUF_LIB_TARGET}
)

set(agent_v1_proto "${CMAKE_CURRENT_SOURCE_DIR}/drex/agent/v1/agent.proto")
set(agent_v1_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/drex/agent/v1")
set(agent_v1_proto_srcs "${agent_v1_generated_dir}/agent.pb.cc")
set(agent_v1_proto_hdrs "${agent_v1_generated_dir}/agent.pb.h")
add_custom_command(
    OUTPUT
        "${agent_v1_proto_srcs}"
        "${agent_v1_proto_hdrs}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${agent_v1_generated_dir}"
    COMMAND ${_PROTOBUF_PROTOC}
    ARGS --cpp_out "${CMAKE_CURRENT_BINARY_DIR}"
         -I "${CMAKE_CURRENT_SOURCE_DIR}"
         "${agent_v1_proto}"
    DEPENDS "${agent_v1_proto}" "${controller_v1_proto}"
)

add_library(drex_agent_v1_proto
    ${agent_v1_proto_srcs}
    ${agent_v1_proto_hdrs}
)
target_include_directories(drex_agent_v1_proto
    PUBLIC
        "${CMAKE_CURRENT_BINARY_DIR}"
)
target_link_libraries(drex_agent_v1_proto
    PUBLIC
        drex_control_v1_proto
        project_options
        project_paths
        ${PROTOBUF_LIB_TARGET}
)

set(compute_v1_proto "${CMAKE_CURRENT_SOURCE_DIR}/drex/compute/v1/compute.proto")
set(compute_v1_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/drex/compute/v1")
set(compute_v1_proto_srcs "${compute_v1_generated_dir}/compute.pb.cc")
set(compute_v1_proto_hdrs "${compute_v1_generated_dir}/compute.pb.h")
add_custom_command(
    OUTPUT
        "${compute_v1_proto_srcs}"
        "${compute_v1_proto_hdrs}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${compute_v1_generated_dir}"
    COMMAND ${_PROTOBUF_PROTOC}
    ARGS --cpp_out "${CMAKE_CURRENT_BINARY_DIR}"
         -I "${CMAKE_CURRENT_SOURCE_DIR}"
         "${compute_v1_proto}"
    DEPENDS "${compute_v1_proto}"
)

add_library(drex_compute_v1_proto
    ${compute_v1_proto_srcs}
    ${compute_v1_proto_hdrs}
)
target_include_directories(drex_compute_v1_proto
    PUBLIC
        "${CMAKE_CURRENT_BINARY_DIR}"
)
target_link_libraries(drex_compute_v1_proto
    PUBLIC
        project_options
        project_paths
        ${PROTOBUF_LIB_TARGET}
)
