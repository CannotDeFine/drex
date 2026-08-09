add_library(drex_runtime_log
    runtime_log.cc
)
target_include_directories(drex_runtime_log
    PUBLIC
        "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(drex_runtime_log
    PUBLIC
        drex::project_options
    PRIVATE
        drex::project_warnings
        ${ABSL_LIBRARIES}
)
drex_enable_static_analysis(drex_runtime_log)

add_library(drex::runtime_log ALIAS drex_runtime_log)
