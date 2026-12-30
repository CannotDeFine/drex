include_guard(GLOBAL)

macro(drex_initialize_project_options)
    option(DREX_WARNINGS_AS_ERRORS "Treat first-party compiler warnings as errors" OFF)
    option(DREX_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
    option(DREX_ENABLE_THREAD_SANITIZER "Enable ThreadSanitizer" OFF)
    option(DREX_ENABLE_CLANG_TIDY "Run clang-tidy while compiling first-party targets" OFF)

    if(DREX_ENABLE_SANITIZERS AND DREX_ENABLE_THREAD_SANITIZER)
        message(FATAL_ERROR
            "AddressSanitizer/UndefinedBehaviorSanitizer and ThreadSanitizer cannot be enabled together"
        )
    endif()

    if(DREX_ENABLE_CLANG_TIDY)
        find_program(DREX_CLANG_TIDY_EXECUTABLE NAMES clang-tidy REQUIRED)
    endif()
endmacro()

function(drex_apply_warnings target)
    if(MSVC)
        target_compile_options(${target} INTERFACE /W4)
        if(DREX_WARNINGS_AS_ERRORS)
            target_compile_options(${target} INTERFACE /WX)
        endif()
        return()
    endif()

    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(${target} INTERFACE
            -Wall
            -Wextra
            -Wpedantic
            -Wformat=2
            -Wundef
        )
        if(DREX_WARNINGS_AS_ERRORS)
            target_compile_options(${target} INTERFACE -Werror)
        endif()
    endif()
endfunction()

function(drex_apply_sanitizers target)
    if(NOT DREX_ENABLE_SANITIZERS AND NOT DREX_ENABLE_THREAD_SANITIZER)
        return()
    endif()

    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        message(FATAL_ERROR "DReX sanitizers require a Clang or GCC toolchain")
    endif()

    if(DREX_ENABLE_THREAD_SANITIZER)
        target_compile_options(${target} INTERFACE
            -fsanitize=thread
            -fno-omit-frame-pointer
        )
        target_link_options(${target} INTERFACE -fsanitize=thread)
        return()
    endif()

    target_compile_options(${target} INTERFACE
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
    )
    target_link_options(${target} INTERFACE -fsanitize=address,undefined)
endfunction()

function(drex_enable_static_analysis target)
    if(NOT DREX_ENABLE_CLANG_TIDY)
        return()
    endif()

    set(drex_clang_tidy_header_filter
        "^${PROJECT_SOURCE_DIR}/(agent|client|controller|common|compute|application/pool_demo|adapters|tests)/"
    )
    set_property(TARGET ${target} PROPERTY CXX_CLANG_TIDY
        "${DREX_CLANG_TIDY_EXECUTABLE};--config-file=${PROJECT_SOURCE_DIR}/.clang-tidy;--header-filter=${drex_clang_tidy_header_filter}"
    )
endfunction()
