add_executable(client_api_test
    client_api_test.cc
)
target_link_libraries(client_api_test
    PRIVATE
        project_options
        project_warnings
        drex_client_runtime
)
drex_enable_static_analysis(client_api_test)

add_test(NAME client_api_test COMMAND client_api_test)
set_tests_properties(client_api_test PROPERTIES TIMEOUT 15)
