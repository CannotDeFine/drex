cmake_minimum_required(VERSION 3.22)
project(DReXGpuRuntimeShareExperiment LANGUAGES CUDA)

add_executable(runtime-share-workload workload.cu)
set_target_properties(runtime-share-workload PROPERTIES
    CUDA_STANDARD 17
    CUDA_STANDARD_REQUIRED YES
    CUDA_EXTENSIONS NO
)
target_compile_options(runtime-share-workload PRIVATE
    -Xcompiler=-Wall,-Wextra,-Werror
)
