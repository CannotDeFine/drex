add_library(drex_client_control
    client_command.cc
    client_config.cc
    client_output.cc
    compute_output.cc
    controller_client.cc
    output_style.cc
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
        drex::rpc_transport
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(drex_client_control)

add_library(drex::client_control ALIAS drex_client_control)

foreach(target IN ITEMS drex_client drex_cli)
    add_executable(${target}
        client_main.cc
        compute_demo.cc
        compute_interrupt.cc
        compute_stream.cc
    )
    target_link_libraries(${target}
        PRIVATE
            drex::project_options
            drex::project_warnings
            drex::client_control
            ${ABSL_LIBRARIES}
    )
    drex_enable_static_analysis(${target})
endforeach()
set_target_properties(drex_client PROPERTIES OUTPUT_NAME "drex-client")
set_target_properties(drex_cli PROPERTIES OUTPUT_NAME "drex")
# Existing build instructions for drex_client also produce the short entrypoint.
add_dependencies(drex_client drex_cli)

foreach(script IN ITEMS compute_demo.py share_demo.py pool_display.py)
    configure_file("${PROJECT_SOURCE_DIR}/scripts/${script}" "drex-tools/${script}" COPYONLY)
    install(FILES "${PROJECT_SOURCE_DIR}/scripts/${script}" DESTINATION "${CMAKE_INSTALL_BINDIR}/drex-tools")
endforeach()
