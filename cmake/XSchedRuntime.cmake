# XSched stays outside the first-party compile/link graph. This option only
# packages a runtime built by scripts/build_deps.sh --with-xsched=cuda.
option(DREX_BUNDLE_XSCHED "Install the pinned external XSched CUDA runtime" OFF)

install(PROGRAMS "${PROJECT_SOURCE_DIR}/scripts/lib/node_runtime.py"
    DESTINATION "${CMAKE_INSTALL_BINDIR}" RENAME drex-node COMPONENT node-runtime)
install(FILES "${PROJECT_SOURCE_DIR}/config/node.example.json"
    DESTINATION "${CMAKE_INSTALL_DOCDIR}/examples" COMPONENT node-runtime)
install(FILES "${PROJECT_SOURCE_DIR}/cmake/xsched.lock.json"
    DESTINATION share/drex COMPONENT node-runtime)

if(DREX_BUNDLE_XSCHED)
    file(READ "${PROJECT_SOURCE_DIR}/cmake/xsched.lock.json" drex_xsched_lock)
    string(JSON drex_xsched_revision GET "${drex_xsched_lock}" revision)
    string(JSON drex_xsched_repository GET "${drex_xsched_lock}" repository)
    set(DREX_XSCHED_ROOT
        "${RPC_THIRD_PARTY_PREFIX}/xsched/${drex_xsched_revision}"
        CACHE PATH "Pinned XSched runtime installation to bundle")
    foreach(required IN ITEMS
        bin/xserver lib/libshimcuda.so lib/libhalcuda.so lib/libpreempt.so
        lib/libcuda.so lib/libcuda.so.1 share/drex/xsched.lock.json
        share/drex/submodules.txt share/licenses/xsched/LICENSE)
        if(NOT EXISTS "${DREX_XSCHED_ROOT}/${required}")
            message(FATAL_ERROR "Missing XSched artifact: ${DREX_XSCHED_ROOT}/${required}. Run scripts/build_deps.sh --with-xsched=cuda")
        endif()
    endforeach()
    foreach(alias IN ITEMS libcuda.so libcuda.so.1)
        file(REAL_PATH "${DREX_XSCHED_ROOT}/lib/${alias}" drex_xsched_alias)
        file(REAL_PATH "${DREX_XSCHED_ROOT}/lib/libshimcuda.so" drex_xsched_shim)
        if(NOT IS_SYMLINK "${DREX_XSCHED_ROOT}/lib/${alias}" OR
           NOT drex_xsched_alias STREQUAL drex_xsched_shim)
            message(FATAL_ERROR "Invalid XSched interception alias: ${alias}")
        endif()
    endforeach()
    file(READ "${DREX_XSCHED_ROOT}/share/drex/xsched.lock.json" drex_xsched_installed_lock)
    string(JSON drex_xsched_installed_revision GET "${drex_xsched_installed_lock}" revision)
    string(JSON drex_xsched_installed_repository GET "${drex_xsched_installed_lock}" repository)
    if(NOT drex_xsched_installed_revision STREQUAL drex_xsched_revision OR
       NOT drex_xsched_installed_repository STREQUAL drex_xsched_repository)
        message(FATAL_ERROR "XSched runtime provenance differs from cmake/xsched.lock.json")
    endif()
    # Private runtime location; never install the interception aliases into the
    # system loader search path. The launcher sets paths for xserver only, and
    # the Agent adapter sets them for CUDA workloads only.
    install(PROGRAMS "${DREX_XSCHED_ROOT}/bin/xserver"
        DESTINATION libexec/drex/xsched/bin COMPONENT node-runtime)
    file(GLOB drex_xsched_libraries "${DREX_XSCHED_ROOT}/lib/*.so*")
    # Valid source aliases may be absolute. Never copy those build-host paths
    # into a deployment: generate equivalent relative links in the build tree.
    set(drex_xsched_alias_directory "${CMAKE_CURRENT_BINARY_DIR}/xsched-cuda-aliases")
    file(MAKE_DIRECTORY "${drex_xsched_alias_directory}")
    foreach(alias IN ITEMS libcuda.so libcuda.so.1)
        list(REMOVE_ITEM drex_xsched_libraries "${DREX_XSCHED_ROOT}/lib/${alias}")
        file(REMOVE "${drex_xsched_alias_directory}/${alias}")
        file(CREATE_LINK libshimcuda.so "${drex_xsched_alias_directory}/${alias}" SYMBOLIC)
        install(FILES "${drex_xsched_alias_directory}/${alias}"
            DESTINATION libexec/drex/xsched/lib COMPONENT node-runtime)
    endforeach()
    install(FILES ${drex_xsched_libraries}
        DESTINATION libexec/drex/xsched/lib
        COMPONENT node-runtime)
    install(FILES
        "${DREX_XSCHED_ROOT}/share/drex/xsched.lock.json"
        "${DREX_XSCHED_ROOT}/share/drex/submodules.txt"
        DESTINATION libexec/drex/xsched/share/drex COMPONENT node-runtime)
    install(DIRECTORY "${DREX_XSCHED_ROOT}/share/licenses/"
        DESTINATION libexec/drex/xsched/share/licenses COMPONENT node-runtime
        PATTERN "*.cpp" EXCLUDE PATTERN "*.py" EXCLUDE)
endif()
