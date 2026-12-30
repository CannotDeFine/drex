set(sdk_dir "${CMAKE_INSTALL_DATADIR}/drex/python/drex")
foreach(source IN ITEMS __init__.py _group.py _linear_pool.py _sharded.py _sharded_linear.py _stream.py)
    configure_file("drex/${source}" "drex/${source}" COPYONLY)
    install(FILES "drex/${source}" DESTINATION "${sdk_dir}")
endforeach()

# The SDK must also work with just the standard library. An instrumented
# shared library cannot be loaded directly by an ordinary Python process.
option(DREX_PYTHON_ACCELERATION "Build optional native client-side FP32 reduction" ON)
if(DREX_PYTHON_ACCELERATION AND NOT DREX_ENABLE_SANITIZERS AND NOT DREX_ENABLE_THREAD_SANITIZER)
    find_package(Python3 3.9 QUIET COMPONENTS Interpreter Development.Module)
    if(Python3_FOUND AND Python3_INTERPRETER_ID STREQUAL "Python")
        set(drex_sdk_interpreter "${Python3_EXECUTABLE}" PARENT_SCOPE)
        Python3_add_library(drex_python_scores MODULE WITH_SOABI scores.cc)
        target_link_libraries(drex_python_scores PRIVATE drex::project_options drex::project_warnings)
        drex_enable_static_analysis(drex_python_scores)
        set_target_properties(drex_python_scores PROPERTIES
            OUTPUT_NAME "fp32" LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/drex")
        install(TARGETS drex_python_scores LIBRARY DESTINATION "${sdk_dir}")
    endif()
endif()
