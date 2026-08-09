function(add_wal_kv_test target source)
    add_executable(${target} ${source})
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${PROJECT_SOURCE_DIR}/src
    )
    target_link_libraries(${target} PRIVATE wal_kv)
    wal_kv_enable_warnings(${target})
    add_test(NAME ${target} COMMAND ${target} ${ARGN})
    set_tests_properties(${target} PROPERTIES TIMEOUT 30)
endfunction()

add_wal_kv_test(wal-kv-codec-tests codec_tests.cpp)
add_wal_kv_test(wal-kv-database-tests database_tests.cpp)
add_wal_kv_test(wal-kv-batch-tests batch_tests.cpp)
add_wal_kv_test(wal-kv-rotation-tests rotation_tests.cpp)
add_wal_kv_test(wal-kv-recovery-tests recovery_tests.cpp)
add_wal_kv_test(wal-kv-corruption-tests corruption_tests.cpp)
add_wal_kv_test(wal-kv-compaction-tests compaction_tests.cpp)
add_wal_kv_test(wal-kv-concurrency-tests concurrency_tests.cpp)

add_wal_kv_test(
    wal-kv-cli-smoke
    cli_smoke.cpp
    $<TARGET_FILE:wal-kv>
)
add_dependencies(wal-kv-cli-smoke wal-kv)

add_wal_kv_test(
    wal-kv-crash-recovery
    crash_recovery.cpp
    $<TARGET_FILE:wal-kv-crash-worker>
)
add_dependencies(wal-kv-crash-recovery wal-kv-crash-worker)
if(WAL_KV_ENABLE_FAILPOINTS)
    target_compile_definitions(wal-kv-crash-recovery PRIVATE
        WAL_KV_ENABLE_FAILPOINTS=1
    )
endif()
set_tests_properties(wal-kv-crash-recovery PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
