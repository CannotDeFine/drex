add_executable(compute_operations_test compute_operations_test.cc)
target_link_libraries(compute_operations_test PRIVATE
    drex_compute_engine drex::project_warnings ${BRPC_LIB} ${BRPC_DEPS} ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(compute_operations_test)
add_test(NAME compute_operations_test COMMAND compute_operations_test)
set_tests_properties(compute_operations_test PROPERTIES TIMEOUT 10 LABELS "unit;tsan")

add_executable(compute_service_test compute_service_test.cc)
target_link_libraries(compute_service_test PRIVATE
    drex_compute_service drex::project_warnings ${BRPC_LIB} ${BRPC_DEPS} ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(compute_service_test)
add_test(NAME compute_service_test COMMAND compute_service_test)
set_tests_properties(compute_service_test PROPERTIES TIMEOUT 15 LABELS "unit;tsan")

add_test(NAME compute_session_test
    COMMAND python3 "${PROJECT_SOURCE_DIR}/scripts/compute_demo.py" cpu --check --build "${PROJECT_BINARY_DIR}"
)
set_tests_properties(compute_session_test PROPERTIES TIMEOUT 60 LABELS integration)

add_test(NAME compute_recovery_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_recovery_test.py" "${PROJECT_BINARY_DIR}"
)
set_tests_properties(compute_recovery_test PROPERTIES TIMEOUT 60 LABELS integration)

add_test(NAME compute_retirement_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_retirement_test.py"
            "${PROJECT_BINARY_DIR}" cpu)
set_tests_properties(compute_retirement_test PROPERTIES TIMEOUT 45 LABELS integration)

add_test(NAME compute_drain_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_drain_test.py"
            "${PROJECT_BINARY_DIR}" cpu)
set_tests_properties(compute_drain_test PROPERTIES TIMEOUT 45 LABELS integration)

add_test(NAME compute_sharing_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_sharing_test.py" "${PROJECT_BINARY_DIR}" cpu
)
set_tests_properties(compute_sharing_test PROPERTIES TIMEOUT 60 LABELS integration)

add_test(NAME compute_lease_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_lease_test.py" "${PROJECT_BINARY_DIR}" cpu
)
set_tests_properties(compute_lease_test PROPERTIES TIMEOUT 45 LABELS integration)

add_test(NAME vector_search_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/vector_search_test.py" "${PROJECT_BINARY_DIR}" cpu
)
set_tests_properties(vector_search_test PROPERTIES TIMEOUT 60 LABELS integration)

# Instrumented CPU batches are much slower; sample enough completed batches
# to keep a single dispatch at the window boundary from dominating the ratio.
set(pool_sample_seconds 1)
if(DREX_ENABLE_SANITIZERS OR DREX_ENABLE_THREAD_SANITIZER)
    set(pool_sample_seconds 3)
endif()
add_test(NAME pool_demo_test COMMAND drex_client demo --seconds ${pool_sample_seconds} --plain)
add_test(NAME pool_uneven_test COMMAND drex_client demo --uneven --seconds ${pool_sample_seconds} --plain)
set_tests_properties(pool_demo_test pool_uneven_test PROPERTIES TIMEOUT 60 LABELS "integration;acceptance")

add_test(NAME pool_metrics_test COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/pool_metrics_test.py")
set_tests_properties(pool_metrics_test PROPERTIES TIMEOUT 5 LABELS "unit")

add_executable(weighted_dispatcher_test weighted_dispatcher_test.cc)
target_link_libraries(weighted_dispatcher_test PRIVATE drex::agent_scheduling drex::project_warnings)
drex_enable_static_analysis(weighted_dispatcher_test)
add_test(NAME weighted_dispatcher_test COMMAND weighted_dispatcher_test)
set_tests_properties(weighted_dispatcher_test PROPERTIES TIMEOUT 5 LABELS "unit;tsan")

add_executable(native_executor_test native_executor_test.cc)
target_link_libraries(native_executor_test PRIVATE drex_demo_executor
    drex::project_warnings ${BRPC_LIB} ${BRPC_DEPS} ${ABSL_LIBRARIES})
drex_enable_static_analysis(native_executor_test)
add_test(NAME native_executor_test COMMAND native_executor_test)
set_tests_properties(native_executor_test PROPERTIES TIMEOUT 15 LABELS "unit;tsan")

get_property(compute_tests DIRECTORY PROPERTY TESTS)
set_property(TEST ${compute_tests} APPEND PROPERTY LABELS compute)

add_test(NAME cuda_check_script_test
    COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/cuda_check_script_test.py)
set_tests_properties(cuda_check_script_test PROPERTIES TIMEOUT 10 LABELS "unit;repository;tsan")

add_test(NAME source_text_check_test COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/source_text_check_test.py)
set_tests_properties(source_text_check_test PROPERTIES TIMEOUT 10 LABELS "unit;repository;tsan")

add_test(NAME dependency_build_test COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/dependency_build_test.py)
set_tests_properties(dependency_build_test PROPERTIES TIMEOUT 20 LABELS "unit;repository;rdma;tsan")

add_test(NAME rdma_check_script_test COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/rdma_check_script_test.py)
set_tests_properties(rdma_check_script_test PROPERTIES TIMEOUT 30 LABELS "unit;repository;rdma;tsan")

add_test(NAME rpc_transport_cmake_test COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/rpc_transport_cmake_test.py)
set_tests_properties(rpc_transport_cmake_test PROPERTIES TIMEOUT 30 LABELS "unit;repository;rdma;tsan")

add_executable(rpc_transport_test rpc_transport_test.cc)
target_link_libraries(rpc_transport_test PRIVATE project_options project_warnings
    drex::rpc_transport drex::agent_control drex::client_control ${BRPC_LIB} ${BRPC_DEPS} ${ABSL_LIBRARIES})
target_compile_definitions(rpc_transport_test PRIVATE DREX_TEST_HAS_RDMA=$<BOOL:${DREX_ENABLE_RDMA}>)
drex_enable_static_analysis(rpc_transport_test)
add_test(NAME rpc_transport_test COMMAND rpc_transport_test)
set_tests_properties(rpc_transport_test PROPERTIES TIMEOUT 10 LABELS "unit;rdma;tsan")
add_test(NAME rpc_transport_cli_test COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/rpc_transport_cli_test.sh
    $<TARGET_FILE:drex_controller> $<TARGET_FILE:drex_agent> $<TARGET_FILE:drex_cli> $<BOOL:${DREX_ENABLE_RDMA}>)
set_tests_properties(rpc_transport_cli_test PROPERTIES TIMEOUT 10 LABELS "integration;cli;rdma")

add_test(NAME node_runtime_test
    COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/node_runtime_test.py)
set_tests_properties(node_runtime_test PROPERTIES TIMEOUT 30 LABELS "integration;deployment")

add_test(NAME xsched_build_test
    COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/xsched_build_test.py)
set_tests_properties(xsched_build_test PROPERTIES TIMEOUT 10 LABELS "unit;repository;tsan")

add_test(NAME gpu_utilization_experiment_test
    COMMAND python3 -B ${PROJECT_SOURCE_DIR}/experiments/01-gpu-utilization/test_experiment.py)
set_tests_properties(gpu_utilization_experiment_test PROPERTIES TIMEOUT 15 LABELS "unit;experiment;tsan")

add_test(NAME cpu_utilization_experiment_test
    COMMAND python3 -B ${PROJECT_SOURCE_DIR}/experiments/02-cpu-utilization/test_experiment.py)
set_tests_properties(cpu_utilization_experiment_test PROPERTIES TIMEOUT 30 LABELS "unit;experiment;tsan")

add_test(NAME cpu_end_to_end_experiment_test
    COMMAND python3 -B ${PROJECT_SOURCE_DIR}/experiments/04-cpu-end-to-end/test_experiment.py)
set_tests_properties(cpu_end_to_end_experiment_test PROPERTIES TIMEOUT 15 LABELS "unit;experiment;tsan")

add_test(NAME gpu_runtime_share_experiment_test
    COMMAND python3 -B ${PROJECT_SOURCE_DIR}/experiments/03-gpu-runtime-share/test_experiment.py)
set_tests_properties(gpu_runtime_share_experiment_test PROPERTIES TIMEOUT 15 LABELS "unit;experiment;tsan")

add_test(NAME experiment_interface_test
    COMMAND python3 -B ${PROJECT_SOURCE_DIR}/experiments/test_interface.py)
set_tests_properties(experiment_interface_test PROPERTIES TIMEOUT 10 LABELS "unit;experiment;tsan")

add_test(NAME experiment_topology_test
    COMMAND python3 -B ${PROJECT_SOURCE_DIR}/experiments/test_topology.py)
set_tests_properties(experiment_topology_test PROPERTIES TIMEOUT 15 LABELS "integration;experiment;tsan")

add_test(
    NAME console_ui_test
    COMMAND
        ${CMAKE_CURRENT_SOURCE_DIR}/console_ui_test.sh
        ${PROJECT_SOURCE_DIR}/scripts/lib/console.sh
)
set_tests_properties(console_ui_test PROPERTIES TIMEOUT 5 LABELS "unit;repository;tsan")

add_test(
    NAME documentation_check_test
    COMMAND
        ${CMAKE_CURRENT_SOURCE_DIR}/documentation_check_test.sh
        ${PROJECT_SOURCE_DIR}/scripts/check_docs.py
)
set_tests_properties(documentation_check_test PROPERTIES TIMEOUT 5 LABELS "unit;repository;tsan")

add_test(
    NAME repository_policy_test
    COMMAND
        ${CMAKE_CURRENT_SOURCE_DIR}/repository_policy_test.sh
        ${PROJECT_SOURCE_DIR}
)
set_tests_properties(repository_policy_test PROPERTIES TIMEOUT 20 LABELS "unit;repository;tsan")

add_test(
    NAME run_hardware_tests_script_test
    COMMAND
        ${CMAKE_CURRENT_SOURCE_DIR}/run_hardware_tests_script_test.sh
        ${PROJECT_SOURCE_DIR}/scripts/run_hardware_tests.sh
)
set_tests_properties(run_hardware_tests_script_test PROPERTIES TIMEOUT 5 LABELS "unit;repository;tsan")

add_test(
    NAME accept_gpu_script_test
    COMMAND
        ${CMAKE_CURRENT_SOURCE_DIR}/accept_gpu_script_test.sh
        --run-test
        ${PROJECT_SOURCE_DIR}/scripts/accept_gpu.sh
)
set_tests_properties(accept_gpu_script_test PROPERTIES TIMEOUT 5 LABELS "unit;repository;tsan")

add_test(
    NAME command_help_test
    COMMAND
        ${CMAKE_CURRENT_SOURCE_DIR}/command_help_test.sh
        $<TARGET_FILE:drex_controller>
        "manages one DReX resource pool"
        $<TARGET_FILE:drex_agent>
        "runs on one DReX device node"
        $<TARGET_FILE:drex_client>
        "controls tasks through the bRPC Controller"
        $<TARGET_FILE:drex_cli>
        "controls tasks through the bRPC Controller"
)
set_tests_properties(command_help_test PROPERTIES TIMEOUT 5 LABELS "integration;cli")

add_executable(runtime_log_test
    runtime_log_test.cc
)
target_link_libraries(runtime_log_test
    PRIVATE
        project_options
        project_warnings
        drex::runtime_log
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(runtime_log_test)

add_test(NAME runtime_log_test COMMAND runtime_log_test)
set_tests_properties(runtime_log_test PROPERTIES TIMEOUT 5 LABELS "unit;tsan")

add_executable(diagnostic_text_test
    diagnostic_text_test.cc
)
target_link_libraries(diagnostic_text_test
    PRIVATE
        project_options
        project_warnings
        drex::diagnostic_text
)
drex_enable_static_analysis(diagnostic_text_test)

add_test(NAME diagnostic_text_test COMMAND diagnostic_text_test)
set_tests_properties(diagnostic_text_test PROPERTIES TIMEOUT 5 LABELS "unit;tsan")

add_executable(resource_controller_test
    resource_controller_test.cc
)
target_link_libraries(resource_controller_test
    PRIVATE
        project_options
        project_warnings
        drex::controller_core
)
drex_enable_static_analysis(resource_controller_test)

add_test(NAME resource_controller_test COMMAND resource_controller_test)
set_tests_properties(resource_controller_test PROPERTIES TIMEOUT 15 LABELS "unit;tsan")

add_test(
    NAME accept_multi_node_script_test
    COMMAND
        ${CMAKE_CURRENT_SOURCE_DIR}/accept_multi_node_script_test.sh
        --run-test
        ${PROJECT_SOURCE_DIR}/scripts/accept_multi_node.sh
)
set_tests_properties(accept_multi_node_script_test PROPERTIES TIMEOUT 15 LABELS "integration;acceptance")

add_executable(controller_service_test
    controller_service_test.cc
)
target_link_libraries(controller_service_test
    PRIVATE
        project_options
        project_warnings
        drex::controller_service
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(controller_service_test)

add_test(NAME controller_service_test COMMAND controller_service_test)
set_tests_properties(controller_service_test PROPERTIES TIMEOUT 15 LABELS integration)
set_property(TEST resource_controller_test controller_service_test APPEND PROPERTY LABELS compute)

add_executable(compute_relay_test compute_relay_test.cc)
target_link_libraries(compute_relay_test PRIVATE
    project_options project_warnings drex::controller_service
    ${BRPC_LIB} ${BRPC_DEPS} ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(compute_relay_test)
add_test(NAME compute_relay_test COMMAND compute_relay_test)
set_tests_properties(compute_relay_test PROPERTIES TIMEOUT 15 LABELS "compute;integration")

add_executable(agent_runtime_test
    agent_runtime_test.cc
)
target_link_libraries(agent_runtime_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_control
        drex::agent_scheduling
        drex::controller_service
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(agent_runtime_test)

add_test(NAME agent_runtime_test COMMAND agent_runtime_test)
set_tests_properties(agent_runtime_test PROPERTIES TIMEOUT 15 LABELS integration)

add_executable(node_command_runtime_test
    node_command_runtime_test.cc
)
target_link_libraries(node_command_runtime_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_control
        drex::controller_service
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(node_command_runtime_test)

add_test(NAME node_command_runtime_test COMMAND node_command_runtime_test)
set_tests_properties(node_command_runtime_test PROPERTIES TIMEOUT 15 LABELS integration)

add_executable(task_lease_runtime_test
    task_lease_runtime_test.cc
)
target_link_libraries(task_lease_runtime_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_control
)
drex_enable_static_analysis(task_lease_runtime_test)

add_test(NAME task_lease_runtime_test COMMAND task_lease_runtime_test)
set_tests_properties(task_lease_runtime_test PROPERTIES TIMEOUT 15 LABELS integration)

add_executable(local_process_executor_test
    local_process_executor_test.cc
)
target_link_libraries(local_process_executor_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_execution
)
drex_enable_static_analysis(local_process_executor_test)

add_test(NAME local_process_executor_test COMMAND local_process_executor_test)
set_tests_properties(local_process_executor_test PROPERTIES TIMEOUT 15 LABELS integration)

add_executable(cgroup_v2_task_isolator_test
    cgroup_v2_task_isolator_test.cc
)
target_link_libraries(cgroup_v2_task_isolator_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_execution
)
drex_enable_static_analysis(cgroup_v2_task_isolator_test)

add_test(NAME cgroup_v2_task_isolator_test COMMAND cgroup_v2_task_isolator_test)
set_tests_properties(cgroup_v2_task_isolator_test PROPERTIES TIMEOUT 15 LABELS integration)

add_executable(task_result_outbox_test
    task_result_outbox_test.cc
)
target_link_libraries(task_result_outbox_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_execution
)
drex_enable_static_analysis(task_result_outbox_test)

add_test(NAME task_result_outbox_test COMMAND task_result_outbox_test)
set_tests_properties(task_result_outbox_test PROPERTIES TIMEOUT 15 LABELS integration)

add_executable(task_execution_loop_test
    task_execution_loop_test.cc
)
target_link_libraries(task_execution_loop_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_execution
        drex::controller_service
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(task_execution_loop_test)

add_test(NAME task_execution_loop_test COMMAND task_execution_loop_test)
set_tests_properties(task_execution_loop_test PROPERTIES TIMEOUT 15 LABELS integration)

add_executable(multi_node_execution_test
    multi_node_execution_test.cc
)
target_link_libraries(multi_node_execution_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_execution
        drex::controller_service
        ${BRPC_LIB}
        ${BRPC_DEPS}
)
drex_enable_static_analysis(multi_node_execution_test)

add_test(NAME multi_node_execution_test COMMAND multi_node_execution_test)
set_tests_properties(multi_node_execution_test PROPERTIES TIMEOUT 20 LABELS "integration;acceptance")

add_executable(client_command_test
    client_command_test.cc
)
target_link_libraries(client_command_test
    PRIVATE
        project_options
        project_warnings
        drex::client_control
)
drex_enable_static_analysis(client_command_test)

add_test(NAME client_command_test COMMAND client_command_test)
set_tests_properties(client_command_test PROPERTIES TIMEOUT 15 LABELS "unit;tsan")

add_executable(client_config_test client_config_test.cc)
target_link_libraries(client_config_test PRIVATE
    project_options project_warnings drex::client_control)
drex_enable_static_analysis(client_config_test)
add_test(NAME client_config_test COMMAND client_config_test)
set_tests_properties(client_config_test PROPERTIES TIMEOUT 5 LABELS "unit;tsan")

add_test(NAME client_cli_test COMMAND bash
    ${CMAKE_CURRENT_SOURCE_DIR}/client_cli_test.sh
    $<TARGET_FILE:drex_cli> $<TARGET_FILE:drex_client>)
set_tests_properties(client_cli_test PROPERTIES TIMEOUT 10 LABELS "integration;cli")

add_executable(client_controller_client_test
    client_controller_client_test.cc
)
target_link_libraries(client_controller_client_test
    PRIVATE
        project_options
        project_warnings
        drex::client_control
        drex::controller_service
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(client_controller_client_test)

add_test(NAME client_controller_client_test COMMAND client_controller_client_test)
set_tests_properties(client_controller_client_test PROPERTIES TIMEOUT 15 LABELS integration)

add_executable(execution_inventory_test
    execution_inventory_test.cc
)
target_link_libraries(execution_inventory_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_execution
)
drex_enable_static_analysis(execution_inventory_test)

add_test(NAME execution_inventory_test COMMAND execution_inventory_test)
set_tests_properties(execution_inventory_test PROPERTIES TIMEOUT 15 LABELS "unit;tsan")

add_executable(xsched_cuda_backend_test
    xsched_cuda_backend_test.cc
)
target_link_libraries(xsched_cuda_backend_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_scheduling
        drex_agent_v1_proto
)
drex_enable_static_analysis(xsched_cuda_backend_test)

add_test(NAME xsched_cuda_backend_test COMMAND xsched_cuda_backend_test)
set_tests_properties(xsched_cuda_backend_test PROPERTIES TIMEOUT 15 LABELS "integration;cuda")

add_executable(inventory_collector_test
    inventory_collector_test.cc
)
target_link_libraries(inventory_collector_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_inventory
)
drex_enable_static_analysis(inventory_collector_test)

add_test(NAME inventory_collector_test COMMAND inventory_collector_test)
set_tests_properties(inventory_collector_test PROPERTIES TIMEOUT 15 LABELS "unit;tsan")

add_executable(linux_cpu_provider_test
    linux_cpu_provider_test.cc
)
target_link_libraries(linux_cpu_provider_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_inventory
)
drex_enable_static_analysis(linux_cpu_provider_test)

add_test(NAME linux_cpu_provider_test COMMAND linux_cpu_provider_test)
set_tests_properties(linux_cpu_provider_test PROPERTIES TIMEOUT 15 LABELS "unit;tsan")

add_executable(nvidia_gpu_provider_test
    nvidia_gpu_provider_test.cc
)
target_link_libraries(nvidia_gpu_provider_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_inventory
)
drex_enable_static_analysis(nvidia_gpu_provider_test)

add_test(NAME nvidia_gpu_provider_test COMMAND nvidia_gpu_provider_test)
set_tests_properties(nvidia_gpu_provider_test PROPERTIES TIMEOUT 15 LABELS "unit;tsan")

add_executable(nvidia_gpu_provider_hardware_test
    nvidia_gpu_provider_hardware_test.cc
)
target_link_libraries(nvidia_gpu_provider_hardware_test
    PRIVATE
        project_options
        project_warnings
        drex::agent_inventory
)
drex_enable_static_analysis(nvidia_gpu_provider_hardware_test)

add_test(NAME nvidia_gpu_provider_hardware_test COMMAND nvidia_gpu_provider_hardware_test)
set_tests_properties(
    nvidia_gpu_provider_hardware_test
    PROPERTIES
        TIMEOUT 15
        SKIP_RETURN_CODE 77
        LABELS "hardware;cuda"
)
