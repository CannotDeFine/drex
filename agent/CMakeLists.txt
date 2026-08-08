add_library(drex_agent_inventory
    inventory_collector.cc
    providers/linux_cpu_provider.cc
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

add_library(drex::agent_inventory ALIAS drex_agent_inventory)
