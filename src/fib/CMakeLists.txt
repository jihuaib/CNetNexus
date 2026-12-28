set(FIB_SOURCES
    fib_main.c
    work/fib_rib.c
    work/fib_os.c
    work/fib_show.c
    work/fib_worker.c
)

add_executable(netnexus-fib fib_proc.c ${FIB_SOURCES})

target_include_directories(netnexus-fib PRIVATE . work)

target_link_libraries(netnexus-fib PRIVATE
    dev_api
    cli_api
    vrf_api
    utils
)

set_target_properties(netnexus-fib PROPERTIES
    BUILD_RPATH "${CMAKE_BINARY_DIR}/lib"
    INSTALL_RPATH "${CMAKE_INSTALL_PREFIX}/lib"
)

add_custom_command(TARGET netnexus-fib POST_BUILD
    COMMAND sudo -n setcap cap_net_admin,cap_net_bind_service=+ep $<TARGET_FILE:netnexus-fib>
    || echo "提示：如需修改内核 FIB，请手动执行：sudo setcap cap_net_admin,cap_net_bind_service=+ep $<TARGET_FILE:netnexus-fib>"
    COMMENT "授予 cap_net_admin + cap_net_bind_service"
)

install(TARGETS netnexus-fib RUNTIME DESTINATION bin)

add_subdirectory(lib)

if(BUILD_TESTING)
    add_executable(fib_shutdown_test ${CMAKE_SOURCE_DIR}/scripts/tests/fib_shutdown_test.c ${FIB_SOURCES})
    target_include_directories(fib_shutdown_test PRIVATE . work)
    target_link_libraries(fib_shutdown_test PRIVATE dev_api cli_api vrf_api utils
        -Wl,--wrap=nn_mpls_config_load -Wl,--wrap=fib_os_mpls_configure -Wl,--wrap=fib_os_srv6_configure
        -Wl,--wrap=g_async_queue_unref)
    add_test(NAME fib_shutdown COMMAND fib_shutdown_test)
    set_tests_properties(fib_shutdown PROPERTIES TIMEOUT 10)
endif()
