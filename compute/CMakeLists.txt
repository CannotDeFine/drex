option(DREX_COMPUTE_CUDA "Enable the cuBLAS compute backend when available" ON)
option(DREX_COMPUTE_SIMD "Enable runtime-dispatched CPU matrix kernels" ON)
option(DREX_COMPUTE_CUDA_TESTS "Require real CUDA execution for compute acceptance tests" OFF)

# The software check links the same kernel source that Vitis synthesizes.
# It must be usable without XRT and cannot register as a hardware target.
add_library(drex_u55c_csim MODULE fpga/provider.cc fpga/drex_matmul.cpp)
target_compile_definitions(drex_u55c_csim PRIVATE DREX_FPGA_CSIM=1)
target_include_directories(drex_u55c_csim PRIVATE "${PROJECT_SOURCE_DIR}")
target_link_libraries(drex_u55c_csim PRIVATE drex::project_options drex::project_warnings)
drex_enable_static_analysis(drex_u55c_csim)
set_target_properties(drex_u55c_csim PROPERTIES PREFIX "" OUTPUT_NAME "drex-u55c-csim")
install(TARGETS drex_u55c_csim LIBRARY DESTINATION "${CMAKE_INSTALL_BINDIR}")

# Operators built from device primitives. Loaded by name at Agent startup and
# never linked, exactly like a library from outside this repository.
add_library(drex_operators MODULE operators/thermal.cc)
target_include_directories(drex_operators PRIVATE "${PROJECT_SOURCE_DIR}")
target_link_libraries(drex_operators PRIVATE drex::project_options drex::project_warnings)
drex_enable_static_analysis(drex_operators)
set_target_properties(drex_operators PROPERTIES PREFIX "" OUTPUT_NAME "drex-operators")
install(TARGETS drex_operators LIBRARY DESTINATION "${CMAKE_INSTALL_BINDIR}")

option(DREX_COMPUTE_U55C "Build the U55C attachment provider and separate operator utility" OFF)
if(DREX_COMPUTE_U55C)
    find_path(DREX_XRT_INCLUDE xrt/xrt_device.h HINTS ENV XILINX_XRT /opt/xilinx/xrt PATH_SUFFIXES include REQUIRED)
    find_library(DREX_XRT_CORE xrt_coreutil HINTS ENV XILINX_XRT /opt/xilinx/xrt PATH_SUFFIXES lib REQUIRED)
    find_library(DREX_XRT_PCIE xrt_core HINTS ENV XILINX_XRT /opt/xilinx/xrt PATH_SUFFIXES lib REQUIRED)
    find_library(DREX_UUID uuid REQUIRED)
    add_library(drex_u55c MODULE fpga/provider.cc)
    target_link_libraries(drex_u55c PRIVATE "${DREX_XRT_PCIE}")
    add_executable(drex_u55c_tool fpga/loader.cc)
    set_target_properties(drex_u55c PROPERTIES PREFIX "" OUTPUT_NAME "drex-u55c")
    set_target_properties(drex_u55c_tool PROPERTIES OUTPUT_NAME "drex-u55c")
    foreach(target drex_u55c drex_u55c_tool)
        drex_enable_static_analysis(${target})
        target_include_directories(${target} SYSTEM PRIVATE "${DREX_XRT_INCLUDE}")
        target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}")
        target_link_libraries(${target} PRIVATE drex::project_options drex::project_warnings
            "${DREX_XRT_CORE}" "${DREX_UUID}")
    endforeach()
    install(TARGETS drex_u55c drex_u55c_tool
        LIBRARY DESTINATION "${CMAKE_INSTALL_BINDIR}" RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()

add_library(drex_compute_engine backend.cc operations.cc operator_registry.cc provider.cc)
if(NOT DREX_COMPUTE_SIMD)
    target_compile_definitions(drex_compute_engine PRIVATE DREX_PORTABLE_CPU=1)
endif()
target_include_directories(drex_compute_engine PUBLIC "${PROJECT_SOURCE_DIR}")
target_link_libraries(drex_compute_engine
    PUBLIC drex::project_options drex_compute_v1_proto
    PRIVATE drex::project_warnings ${CMAKE_DL_LIBS}
)
install(FILES operator_v1.h provider_v1.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/drex/compute")
if(DREX_COMPUTE_CUDA)
    find_package(CUDAToolkit QUIET)
    if(TARGET CUDA::cublas AND TARGET CUDA::cudart)
        target_compile_definitions(drex_compute_engine PRIVATE DREX_COMPUTE_CUDA=1)
        add_library(drex_compute_cuda MODULE cuda_backend.cc)
        set_target_properties(drex_compute_cuda PROPERTIES PREFIX "" OUTPUT_NAME "drex-compute-cuda")
        target_include_directories(drex_compute_cuda PRIVATE "${PROJECT_SOURCE_DIR}")
        target_link_libraries(drex_compute_cuda PRIVATE drex::project_options drex::project_warnings
            CUDA::cublas CUDA::cudart)
        drex_enable_static_analysis(drex_compute_cuda)
        install(TARGETS drex_compute_cuda LIBRARY DESTINATION "${CMAKE_INSTALL_BINDIR}")
        message(STATUS "DReX compute: on-demand cuBLAS module enabled")
    else()
        message(STATUS "DReX compute: CPU only (cuBLAS unavailable)")
    endif()
endif()
if(DREX_COMPUTE_CUDA_TESTS AND
   (NOT BUILD_TESTING OR NOT DREX_COMPUTE_CUDA OR NOT TARGET CUDA::cublas OR NOT TARGET CUDA::cudart))
    message(FATAL_ERROR "CUDA compute acceptance requires BUILD_TESTING, DREX_COMPUTE_CUDA, cuBLAS and cudart")
endif()
drex_enable_static_analysis(drex_compute_engine)

add_library(drex_compute_service direct_service.cc progress_reporter.cc relay_worker.cc service.cc)
target_link_libraries(drex_compute_service
    PUBLIC drex_compute_engine drex::agent_control drex::agent_scheduling
    PRIVATE drex::agent_inventory drex::project_warnings ${BRPC_LIB} ${BRPC_DEPS} ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(drex_compute_service)

add_executable(drex_compute_agent agent_main.cc)
add_dependencies(drex_compute_agent drex_operators drex_u55c_csim)
if(TARGET drex_u55c)
    add_dependencies(drex_compute_agent drex_u55c drex_u55c_tool)
endif()
if(TARGET drex_compute_cuda)
    add_dependencies(drex_compute_agent drex_compute_cuda)
endif()
set_target_properties(drex_compute_agent PROPERTIES OUTPUT_NAME drex-compute-agent)
target_link_libraries(drex_compute_agent PRIVATE
    drex::project_warnings drex_compute_service ${BRPC_LIB} ${BRPC_DEPS} ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(drex_compute_agent)

add_library(drex_compute_client device.cc vector_index.cc)
target_include_directories(drex_compute_client PUBLIC "${PROJECT_SOURCE_DIR}")
target_link_libraries(drex_compute_client
    PUBLIC drex::project_options
    PRIVATE drex::project_warnings drex::client_control drex_compute_v1_proto
            ${BRPC_LIB} ${BRPC_DEPS} ${ABSL_LIBRARIES}
)
add_library(drex::compute ALIAS drex_compute_client)
drex_enable_static_analysis(drex_compute_client)
foreach(target IN ITEMS drex_client drex_cli)
    target_link_libraries(${target} PRIVATE drex::compute)
endforeach()
