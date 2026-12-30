add_library(drex_demo_executor executor.cc)
target_link_libraries(drex_demo_executor PUBLIC
    drex::agent_control drex::agent_scheduling drex_compute_engine
    PRIVATE drex::project_warnings)
drex_enable_static_analysis(drex_demo_executor)

add_executable(drex_demo_agent agent_main.cc)
if(TARGET drex_compute_cuda)
    # Installed Agents already share one bin directory. Keep the same
    # adjacent module layout for the separate demo build directory.
    add_dependencies(drex_demo_agent drex_compute_cuda)
    add_custom_command(TARGET drex_demo_agent POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E create_symlink
            "$<TARGET_FILE:drex_compute_cuda>"
            "$<TARGET_FILE_DIR:drex_demo_agent>/$<TARGET_FILE_NAME:drex_compute_cuda>"
        VERBATIM)
endif()
set_target_properties(drex_demo_agent PROPERTIES OUTPUT_NAME drex-demo-agent)
target_link_libraries(drex_demo_agent PRIVATE drex_demo_executor
    drex::project_warnings ${BRPC_LIB} ${BRPC_DEPS} ${ABSL_LIBRARIES})
drex_enable_static_analysis(drex_demo_agent)
