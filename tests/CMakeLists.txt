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

add_executable(compute_direct_test compute_direct_test.cc)
target_link_libraries(compute_direct_test PRIVATE
    drex_compute_service drex::project_warnings ${BRPC_LIB} ${BRPC_DEPS} ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(compute_direct_test)
add_test(NAME compute_direct_test COMMAND compute_direct_test)
set_tests_properties(compute_direct_test PROPERTIES TIMEOUT 15 LABELS "compute;unit;tsan")

add_library(compute_provider_fixture MODULE compute_provider_fixture.c)
target_include_directories(compute_provider_fixture PRIVATE "${PROJECT_SOURCE_DIR}")
target_link_libraries(compute_provider_fixture PRIVATE drex::project_warnings drex::project_options)
drex_enable_static_analysis(compute_provider_fixture)
add_test(NAME compute_provider_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_provider_test.py" "${PROJECT_BINARY_DIR}"
            "$<TARGET_FILE:compute_provider_fixture>"
)
set_tests_properties(compute_provider_test PROPERTIES TIMEOUT 60 LABELS integration)

add_library(operator_fixture MODULE operator_fixture.c)
target_include_directories(operator_fixture PRIVATE "${PROJECT_SOURCE_DIR}")
target_link_libraries(operator_fixture PRIVATE drex::project_warnings drex::project_options)
add_test(NAME operator_framework_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/operator_framework_test.py"
            "${PROJECT_BINARY_DIR}" "$<TARGET_FILE:operator_fixture>" "--compiler=${CMAKE_C_COMPILER}")
set_tests_properties(operator_framework_test PROPERTIES TIMEOUT 120 LABELS "compute;integration;acceptance")
add_test(NAME compute_direct_data_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_direct_data_test.py"
            "${PROJECT_BINARY_DIR}" "$<TARGET_FILE:operator_fixture>" "--compiler=${CMAKE_C_COMPILER}")
set_tests_properties(compute_direct_data_test PROPERTIES TIMEOUT 90 LABELS "compute;integration;acceptance")

add_executable(u55c_kernel_test u55c_kernel_test.cc "${PROJECT_SOURCE_DIR}/compute/fpga/drex_matmul.cpp")
target_link_libraries(u55c_kernel_test PRIVATE drex::project_options drex::project_warnings)
drex_enable_static_analysis(u55c_kernel_test)
add_test(NAME u55c_kernel_test COMMAND u55c_kernel_test)
set_tests_properties(u55c_kernel_test PROPERTIES TIMEOUT 15 LABELS "compute;unit")
add_test(NAME u55c_pool_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/u55c_pool_test.py" "${PROJECT_BINARY_DIR}")
set_tests_properties(u55c_pool_test PROPERTIES TIMEOUT 180 LABELS "compute;integration")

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

add_test(NAME compute_yield_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_yield_test.py"
            "${PROJECT_BINARY_DIR}" cpu)
set_tests_properties(compute_yield_test PROPERTIES TIMEOUT 45 LABELS integration)

add_test(NAME compute_interference_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_interference_test.py"
            "${PROJECT_BINARY_DIR}" cpu)
set_tests_properties(compute_interference_test PROPERTIES TIMEOUT 60 LABELS integration)

add_test(NAME compute_sharing_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_sharing_test.py" "${PROJECT_BINARY_DIR}" cpu
)
set_tests_properties(compute_sharing_test PROPERTIES TIMEOUT 60 LABELS integration)

add_test(NAME compute_lease_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_lease_test.py" "${PROJECT_BINARY_DIR}" cpu
)
set_tests_properties(compute_lease_test PROPERTIES TIMEOUT 45 LABELS integration)

add_test(NAME compute_priority_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_priority_test.py" "${PROJECT_BINARY_DIR}" cpu
)
set_tests_properties(compute_priority_test PROPERTIES TIMEOUT 45 LABELS integration)

add_test(NAME compute_apply_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_apply_test.py" "${PROJECT_BINARY_DIR}" cpu
)
set_tests_properties(compute_apply_test PROPERTIES TIMEOUT 90 LABELS integration)

# Exercise both weight phases and verify all replies/counters, without
# imposing a throughput threshold on a shared or instrumented test host.
add_test(NAME compute_fairness_test
    COMMAND python3 -B -W error::ResourceWarning "${PROJECT_SOURCE_DIR}/scripts/compute_fairness.py"
            --build "${PROJECT_BINARY_DIR}" --seconds=0.1 --steps=2 --rows=65 --json
)
set_tests_properties(compute_fairness_test PROPERTIES TIMEOUT 60 LABELS integration)

add_test(NAME compute_pool_fairness_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_pool_fairness_test.py" "$<TARGET_FILE:drex_client>")
set_tests_properties(compute_pool_fairness_test PROPERTIES TIMEOUT 90 LABELS integration)

add_test(NAME compute_probe_stop_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_probe_stop_test.py" "${PROJECT_BINARY_DIR}")
set_tests_properties(compute_probe_stop_test PROPERTIES TIMEOUT 90 LABELS integration)

add_test(NAME compute_stream_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_stream_test.py" "${PROJECT_BINARY_DIR}" cpu
)
set_tests_properties(compute_stream_test PROPERTIES TIMEOUT 60 LABELS integration)

add_test(NAME python_compute_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/python_compute_test.py"
            "${PROJECT_BINARY_DIR}" cpu
)
set_tests_properties(python_compute_test PROPERTIES TIMEOUT 70 LABELS integration)

add_test(NAME sharded_index_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/sharded_index_test.py"
            "${PROJECT_BINARY_DIR}" cpu sim-npu
)
set_tests_properties(sharded_index_test PROPERTIES TIMEOUT 70 LABELS "integration;acceptance")

add_test(NAME linear_pool_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/linear_pool_test.py"
            "${PROJECT_BINARY_DIR}" cpu sim-fpga sim-npu sim-dpu sim-asic)
set_tests_properties(linear_pool_test PROPERTIES TIMEOUT 90 LABELS "integration;acceptance")

add_test(NAME sharded_linear_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/sharded_linear_test.py"
            "${PROJECT_BINARY_DIR}" cpu sim-fpga sim-npu sim-dpu sim-asic)
set_tests_properties(sharded_linear_test PROPERTIES TIMEOUT 90 LABELS "integration;acceptance")

if(TARGET drex_python_scores)
    add_test(NAME score_tiles_test
        COMMAND "${drex_sdk_interpreter}" -B "${CMAKE_CURRENT_SOURCE_DIR}/score_tiles_test.py"
                "${PROJECT_BINARY_DIR}/python")
    set_tests_properties(score_tiles_test PROPERTIES TIMEOUT 15 LABELS unit)
endif()

add_test(NAME batch_predict_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/batch_predict_test.py"
            "${PROJECT_BINARY_DIR}" cpu sim-fpga sim-npu sim-dpu sim-asic)
set_tests_properties(batch_predict_test PROPERTIES TIMEOUT 90 LABELS "integration;acceptance")

add_test(NAME nearest_rows_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/nearest_rows_test.py" "${PROJECT_BINARY_DIR}" cpu sim-npu)
set_tests_properties(nearest_rows_test PROPERTIES TIMEOUT 90 LABELS "integration;acceptance")

add_test(NAME table_commands_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/table_commands_test.py" "${PROJECT_BINARY_DIR}")
set_tests_properties(table_commands_test PROPERTIES TIMEOUT 60 LABELS "integration;acceptance")

add_test(NAME compute_auto_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_auto_test.py"
            "${PROJECT_BINARY_DIR}" cpu)
set_tests_properties(compute_auto_test PROPERTIES TIMEOUT 60 LABELS "integration;acceptance")

add_test(NAME compute_affinity_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_affinity_test.py"
            "${PROJECT_BINARY_DIR}")
set_tests_properties(compute_affinity_test PROPERTIES TIMEOUT 45 LABELS integration)

add_test(NAME compute_sessions_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_sessions_test.py"
            "${PROJECT_BINARY_DIR}")
set_tests_properties(compute_sessions_test PROPERTIES TIMEOUT 60 LABELS "integration;acceptance")

add_test(NAME compute_burst_test
    COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_burst_test.py"
            "${PROJECT_BINARY_DIR}" --reference
)
set_tests_properties(compute_burst_test PROPERTIES TIMEOUT 90 LABELS integration)

add_test(NAME compute_reference_pool_test COMMAND drex_client pool --reference --check)
set_tests_properties(compute_reference_pool_test PROPERTIES TIMEOUT 75 LABELS integration)

add_test(NAME compute_scenario_test COMMAND drex_client pool --reference --demo)
set_tests_properties(compute_scenario_test PROPERTIES TIMEOUT 75 LABELS "integration;acceptance")

add_test(NAME compute_elastic_test COMMAND drex_client pool --reference --elastic)
set_tests_properties(compute_elastic_test PROPERTIES TIMEOUT 90 LABELS "integration;acceptance")

add_test(NAME compute_pool_coverage_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_pool_coverage_test.py" "$<TARGET_FILE:drex_client>")
set_tests_properties(compute_pool_coverage_test PROPERTIES TIMEOUT 90 LABELS "integration;acceptance")

add_test(NAME compute_pool_stop_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_pool_stop_test.py" "$<TARGET_FILE:drex_client>"
)
set_tests_properties(compute_pool_stop_test PROPERTIES TIMEOUT 90 LABELS integration)

add_test(NAME compute_tier_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_tier_test.py" "${PROJECT_BINARY_DIR}"
)
set_tests_properties(compute_tier_test PROPERTIES TIMEOUT 90 LABELS "integration;acceptance")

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

if(DREX_COMPUTE_CUDA_TESTS)
    set(cuda_tests)
    foreach(case IN ITEMS compute_sharing compute_retirement compute_drain compute_yield compute_lease compute_priority compute_apply
                          compute_stream python_compute vector_search compute_interference compute_auto)
        add_test(NAME ${case}_cuda_test
            COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/${case}_test.py"
                    "${PROJECT_BINARY_DIR}" gpu)
        list(APPEND cuda_tests ${case}_cuda_test)
    endforeach()
    add_test(NAME sharded_index_cuda_test
        COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/sharded_index_test.py"
                "${PROJECT_BINARY_DIR}" cpu gpu sim-fpga sim-npu sim-dpu sim-asic)
    add_test(NAME operator_framework_cuda_test
        COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/operator_framework_test.py"
                "${PROJECT_BINARY_DIR}" "$<TARGET_FILE:operator_fixture>" --cuda)
    add_test(NAME compute_pool_cuda_test COMMAND drex_client pool --cuda --reference --check)
    add_test(NAME compute_fairness_cuda_test
        COMMAND python3 -B -W error::ResourceWarning "${PROJECT_SOURCE_DIR}/scripts/compute_fairness.py"
                --build "${PROJECT_BINARY_DIR}" --seconds=0.2 --steps=4 --cuda --json)
    add_test(NAME compute_pool_fairness_cuda_test
        COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_pool_fairness_test.py" "$<TARGET_FILE:drex_client>" --cuda)
    add_test(NAME compute_chain_interference_cuda_test
        COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_interference_test.py"
                "${PROJECT_BINARY_DIR}" gpu --steps=128)
    add_test(NAME linear_pool_cuda_test
        COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/linear_pool_test.py"
                "${PROJECT_BINARY_DIR}" cpu gpu sim-fpga sim-npu sim-dpu sim-asic)
    add_test(NAME sharded_linear_cuda_test
        COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/sharded_linear_test.py"
                "${PROJECT_BINARY_DIR}" cpu gpu sim-fpga sim-npu sim-dpu sim-asic)
    list(APPEND cuda_tests sharded_linear_cuda_test)
    add_test(NAME batch_predict_cuda_test
        COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/batch_predict_test.py"
                "${PROJECT_BINARY_DIR}" cpu gpu sim-fpga sim-npu sim-dpu sim-asic)
    add_test(NAME nearest_rows_cuda_test
        COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/nearest_rows_test.py"
                "${PROJECT_BINARY_DIR}" cpu gpu sim-fpga sim-npu sim-dpu sim-asic)
    list(APPEND cuda_tests compute_fairness_cuda_test linear_pool_cuda_test batch_predict_cuda_test nearest_rows_cuda_test)
    list(APPEND cuda_tests compute_pool_fairness_cuda_test compute_chain_interference_cuda_test)
    add_test(NAME compute_device_cuda_test
        COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_cuda_device_test.py" "${PROJECT_BINARY_DIR}")
    add_test(NAME compute_burst_cuda_test
        COMMAND python3 -B -W error::ResourceWarning "${CMAKE_CURRENT_SOURCE_DIR}/compute_burst_test.py"
                "${PROJECT_BINARY_DIR}" --cuda --reference)
    add_test(NAME compute_scenario_cuda_test COMMAND drex_client pool --cuda --reference --demo)
    add_test(NAME compute_elastic_cuda_test COMMAND drex_client pool --cuda --reference --elastic)
    add_test(NAME compute_pool_coverage_cuda_test
        COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_pool_coverage_test.py" "$<TARGET_FILE:drex_client>" --cuda)
    list(APPEND cuda_tests compute_elastic_cuda_test compute_pool_coverage_cuda_test operator_framework_cuda_test)
    add_test(NAME pool_demo_cuda_test COMMAND drex_client demo --cuda --seconds 3 --plain)
    add_test(NAME pool_uneven_cuda_test COMMAND drex_client demo --cuda --uneven --seconds 3 --plain)
    set_tests_properties(${cuda_tests} sharded_index_cuda_test compute_pool_cuda_test compute_burst_cuda_test
        compute_scenario_cuda_test pool_demo_cuda_test pool_uneven_cuda_test compute_device_cuda_test
        PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE LABELS "integration;cuda;hardware")
endif()

# All tests in this section exercise primitive sessions or native scheduling.
add_test(NAME compute_coverage_test
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/compute_coverage_test.py")
set_tests_properties(compute_coverage_test PROPERTIES TIMEOUT 15 LABELS "unit;acceptance")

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
set_tests_properties(repository_policy_test PROPERTIES TIMEOUT 60 LABELS "unit;repository;tsan")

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
set_tests_properties(task_execution_loop_test PROPERTIES TIMEOUT 90 LABELS integration)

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
