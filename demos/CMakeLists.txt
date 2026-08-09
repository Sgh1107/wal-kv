function(add_wal_kv_demo target)
    string(REPLACE "-" "_" source_name "${target}")
    add_executable(wal-kv-${target} ${source_name}.cpp)
    target_compile_features(wal-kv-${target} PRIVATE cxx_std_17)
    target_link_libraries(wal-kv-${target} PRIVATE wal_kv)
    wal_kv_enable_warnings(wal-kv-${target})
endfunction()

if(WAL_KV_BUILD_DEMOS)
    add_wal_kv_demo(basic-demo)
endif()

# The crash matrix uses this controlled child even when user-facing demos are disabled.
if(WAL_KV_BUILD_DEMOS OR (WAL_KV_BUILD_TESTS AND BUILD_TESTING))
    add_wal_kv_demo(crash-worker)
endif()
