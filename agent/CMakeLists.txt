add_library(drex_agent_inventory
    inventory_collector.cc
    providers/linux_cpu_provider.cc
    providers/nvidia_gpu_provider.cc
    resource_provider.cc
)
target_include_directories(drex_agent_inventory
    PUBLIC
        "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(drex_agent_inventory
    PUBLIC
        drex::project_options
    PRIVATE
        drex::project_warnings
)
drex_enable_static_analysis(drex_agent_inventory)

find_path(DREX_NVML_INCLUDE_DIR
    NAMES nvml.h
    HINTS "$ENV{CUDA_PATH}" "$ENV{CUDA_HOME}" "/usr/local/cuda"
    PATH_SUFFIXES include
)
find_library(DREX_NVML_LIBRARY
    NAMES nvidia-ml libnvidia-ml.so.1
    HINTS "$ENV{CUDA_PATH}" "$ENV{CUDA_HOME}" "/usr/local/cuda"
    PATH_SUFFIXES lib lib64
)

if(DREX_NVML_INCLUDE_DIR AND DREX_NVML_LIBRARY)
    target_compile_definitions(drex_agent_inventory PRIVATE DREX_HAS_NVML=1)
    target_include_directories(drex_agent_inventory SYSTEM PRIVATE "${DREX_NVML_INCLUDE_DIR}")
    target_link_libraries(drex_agent_inventory PRIVATE "${DREX_NVML_LIBRARY}")
    message(STATUS "DReX NVIDIA provider: NVML enabled")
else()
    target_compile_definitions(drex_agent_inventory PRIVATE DREX_HAS_NVML=0)
    message(STATUS "DReX NVIDIA provider: NVML unavailable; runtime provider will report unavailable")
endif()

find_path(DREX_CUDA_DRIVER_INCLUDE_DIR
    NAMES cuda.h
    HINTS "$ENV{CUDA_PATH}" "$ENV{CUDA_HOME}" "/usr/local/cuda"
    PATH_SUFFIXES include
)
find_library(DREX_CUDA_DRIVER_LIBRARY
    NAMES cuda
    HINTS "$ENV{CUDA_PATH}" "$ENV{CUDA_HOME}" "/usr/local/cuda"
    PATH_SUFFIXES lib lib64 lib64/stubs
)

if(DREX_NVML_INCLUDE_DIR AND DREX_NVML_LIBRARY AND DREX_CUDA_DRIVER_INCLUDE_DIR AND DREX_CUDA_DRIVER_LIBRARY)
    target_compile_definitions(drex_agent_inventory PRIVATE DREX_HAS_CUDA_DRIVER=1)
    target_include_directories(drex_agent_inventory SYSTEM PRIVATE "${DREX_CUDA_DRIVER_INCLUDE_DIR}")
    target_link_libraries(drex_agent_inventory PRIVATE "${DREX_CUDA_DRIVER_LIBRARY}")
else()
    target_compile_definitions(drex_agent_inventory PRIVATE DREX_HAS_CUDA_DRIVER=0)
endif()

add_library(drex::agent_inventory ALIAS drex_agent_inventory)

add_library(drex_agent_scheduling
    scheduling/allocation_validator.cc
    scheduling/scheduling_backend.cc
    scheduling/scheduling_backend_factory.cc
    scheduling/scheduling_backend_health.cc
    scheduling/weighted_dispatcher.cc
    scheduling/xsched_cuda_backend.cc
)
target_include_directories(drex_agent_scheduling
    PUBLIC
        "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(drex_agent_scheduling
    PUBLIC
        drex::project_options
        drex_control_v1_proto
    PRIVATE
        drex::project_warnings
        ${BRPC_LIB}
        ${BRPC_DEPS}
)
drex_enable_static_analysis(drex_agent_scheduling)

add_library(drex::agent_scheduling ALIAS drex_agent_scheduling)

add_library(drex_agent_control
    agent_service.cc
    agent_runtime.cc
    command_executor.cc
    controller_client.cc
    node_command_runtime.cc
    task_lease_runtime.cc
)
target_include_directories(drex_agent_control
    PUBLIC
        "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(drex_agent_control
    PUBLIC
        drex::project_options
        drex_agent_v1_proto
        drex_control_v1_proto
    PRIVATE
        drex::project_warnings
        drex::rpc_transport
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(drex_agent_control)

add_library(drex::agent_control ALIAS drex_agent_control)

add_library(drex_agent_execution
    cgroup_v2_task_isolator.cc
    execution_inventory.cc
    local_process_executor.cc
    process_group.cc
    task_isolator.cc
    task_result_outbox.cc
)
target_include_directories(drex_agent_execution
    PUBLIC
        "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(drex_agent_execution
    PUBLIC
        drex::agent_control
        drex::agent_scheduling
    PRIVATE
        drex::project_warnings
)
drex_enable_static_analysis(drex_agent_execution)

add_library(drex::agent_execution ALIAS drex_agent_execution)

add_executable(drex_agent
    agent_main.cc
)
set_target_properties(drex_agent PROPERTIES OUTPUT_NAME "drex-agent")
target_link_libraries(drex_agent
    PRIVATE
        drex::project_options
        drex::project_warnings
        drex::agent_inventory
        drex::agent_control
        drex::agent_execution
        drex::runtime_log
        drex::rpc_transport
        ${BRPC_LIB}
        ${BRPC_DEPS}
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(drex_agent)
