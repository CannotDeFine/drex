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
