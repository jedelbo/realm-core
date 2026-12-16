if(REALM_ENABLE_SYNC)
    add_executable(realm-benchmark-sync bench_transform.cpp ../test_all.cpp)
    add_dependencies(benchmarks realm-benchmark-sync)
    # Sync lib is included with SyncServer
    target_link_libraries(realm-benchmark-sync TestUtil SyncServer)

    # It reads the CPU time of the server's thread from /proc
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(realm-benchmark-flx bench_flx_download.cpp ../test_all.cpp)
        add_dependencies(benchmarks realm-benchmark-flx)
        target_link_libraries(realm-benchmark-flx TestUtil SyncServer)
    endif()
endif()
