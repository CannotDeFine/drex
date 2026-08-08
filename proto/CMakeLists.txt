set(remote_proto "${CMAKE_CURRENT_SOURCE_DIR}/remote_service.proto")
get_filename_component(remote_proto_path "${remote_proto}" PATH)
set(remote_proto_srcs "${CMAKE_CURRENT_BINARY_DIR}/remote_service.pb.cc")
set(remote_proto_hdrs "${CMAKE_CURRENT_BINARY_DIR}/remote_service.pb.h")
add_custom_command(
    OUTPUT "${remote_proto_srcs}" "${remote_proto_hdrs}"
    COMMAND ${_PROTOBUF_PROTOC}
    ARGS --cpp_out "${CMAKE_CURRENT_BINARY_DIR}/"
         -I "${remote_proto_path}"
         "${remote_proto}"
    DEPENDS "${remote_proto}"
)

add_library(remote_service_proto
    ${remote_proto_srcs}
    ${remote_proto_hdrs}
)
target_include_directories(remote_service_proto
    PUBLIC
        "${CMAKE_CURRENT_BINARY_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(remote_service_proto
    PUBLIC
        project_options
        project_paths
        ${PROTOBUF_LIB_TARGET}
)

set(resource_control_proto "${CMAKE_CURRENT_SOURCE_DIR}/resource_control.proto")
get_filename_component(resource_control_path "${resource_control_proto}" PATH)
set(resource_control_proto_srcs "${CMAKE_CURRENT_BINARY_DIR}/resource_control.pb.cc")
set(resource_control_proto_hdrs "${CMAKE_CURRENT_BINARY_DIR}/resource_control.pb.h")
add_custom_command(
    OUTPUT "${resource_control_proto_hdrs}" "${resource_control_proto_srcs}"
    COMMAND ${_PROTOBUF_PROTOC}
    ARGS --cpp_out "${CMAKE_CURRENT_BINARY_DIR}/"
         -I "${resource_control_path}/"
         "${resource_control_proto}"
    DEPENDS "${resource_control_proto}"
)

add_library(resource_control_proto
    ${resource_control_proto_hdrs}
    ${resource_control_proto_srcs}
)
target_include_directories(resource_control_proto
    PUBLIC
        "${CMAKE_CURRENT_BINARY_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(resource_control_proto
    PUBLIC
        project_options
        project_paths
        ${PROTOBUF_LIB_TARGET}
)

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
