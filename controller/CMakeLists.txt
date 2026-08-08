add_library(drex_controller_core
    resource_controller.cc
)
target_include_directories(drex_controller_core
    PUBLIC
        "${PROJECT_SOURCE_DIR}"
)
target_link_libraries(drex_controller_core
    PUBLIC
        drex::project_options
    PRIVATE
        drex::project_warnings
)
drex_enable_static_analysis(drex_controller_core)

add_library(drex::controller_core ALIAS drex_controller_core)
