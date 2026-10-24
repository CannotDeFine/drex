cmake_minimum_required(VERSION 3.22)
project(DReXGpuUtilizationExperiment LANGUAGES CUDA)

add_executable(gpu-utilization-workload workload.cu)
set_target_properties(gpu-utilization-workload PROPERTIES
    CUDA_STANDARD 17
    CUDA_STANDARD_REQUIRED YES
    CUDA_EXTENSIONS NO
)
target_compile_options(gpu-utilization-workload PRIVATE
    -Xcompiler=-Wall,-Wextra,-Werror
)
