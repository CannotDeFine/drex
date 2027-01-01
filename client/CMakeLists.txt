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
        operator_command.cc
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

foreach(script IN ITEMS compute_demo.py compute_pool.py compute_scenario.py share_demo.py pool_display.py
                        compute_elastic.py compute_fairness.py check_compute_provider.py compute_coverage.py
                        compute_probe.py compute_tables.py)
    configure_file("${PROJECT_SOURCE_DIR}/scripts/${script}" "drex-tools/${script}" COPYONLY)
    install(FILES "${PROJECT_SOURCE_DIR}/scripts/${script}" DESTINATION "${CMAKE_INSTALL_BINDIR}/drex-tools")
endforeach()

foreach(script IN ITEMS batch_predict.py nearest_rows.py compute_table.py)
    configure_file("${PROJECT_SOURCE_DIR}/examples/${script}" "drex-tools/${script}" COPYONLY)
    install(FILES "${PROJECT_SOURCE_DIR}/examples/${script}" DESTINATION "${CMAKE_INSTALL_BINDIR}/drex-tools")
endforeach()

# Resolve our SDK relative to the tool, not the process's working directory.
# Keep installed tools relocatable and free of build/source-tree paths.
set(sdk_loader "${PROJECT_SOURCE_DIR}/scripts/compute_sdk.py")
if(TARGET drex_python_scores)
    add_dependencies(drex_client drex_python_scores)
    file(RELATIVE_PATH DREX_SDK_PATH "${CMAKE_CURRENT_BINARY_DIR}/drex-tools" "${PROJECT_BINARY_DIR}/python")
else()
    file(RELATIVE_PATH DREX_SDK_PATH "${CMAKE_CURRENT_BINARY_DIR}/drex-tools" "${PROJECT_SOURCE_DIR}/python")
endif()
configure_file("${sdk_loader}" "drex-tools/compute_sdk.py" @ONLY)
file(RELATIVE_PATH DREX_SDK_PATH "${CMAKE_INSTALL_FULL_BINDIR}/drex-tools"
     "${CMAKE_INSTALL_FULL_DATADIR}/drex/python")
configure_file("${sdk_loader}" "install-tools/compute_sdk.py" @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/install-tools/compute_sdk.py"
        DESTINATION "${CMAKE_INSTALL_BINDIR}/drex-tools")
