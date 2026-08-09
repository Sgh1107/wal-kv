cmake_minimum_required(VERSION 3.20)

project(wal_kv VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "wal-kv currently supports Linux only")
endif()

find_package(Threads REQUIRED)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(WAL_KV_BUILD_TESTS "Build wal-kv self-contained tests" ON)
option(WAL_KV_BUILD_DEMOS "Build wal-kv demos" ON)
option(WAL_KV_BUILD_BENCHMARKS "Build wal-kv benchmarks" ON)
option(WAL_KV_ENABLE_FAILPOINTS "Enable deterministic crash failpoints" OFF)

if(WAL_KV_BUILD_TESTS)
    include(CTest)
endif()

function(wal_kv_enable_warnings target)
    target_compile_options(${target} PRIVATE
        $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-Wall>
        $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-Wextra>
        $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-Wpedantic>
        $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-Wshadow>
        $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-Wconversion>
    )
endfunction()

add_library(wal_kv
    src/crc32c.cpp
    src/database.cpp
    src/database_engine_v2.cpp
    src/error.cpp
    src/failpoint.cpp
    src/file_io.cpp
    src/file_lock.cpp
    src/generation_builder_v2.cpp
    src/inspection_v2.cpp
    src/operation_id.cpp
    src/record_io_v2.cpp
    src/recovery_v2.cpp
    src/storage_format_v2.cpp
    src/storage_v2.cpp
    src/wal_scanner_v2.cpp
)
add_library(wal_kv::wal_kv ALIAS wal_kv)

target_compile_features(wal_kv PUBLIC cxx_std_17)
target_compile_definitions(wal_kv PUBLIC _FILE_OFFSET_BITS=64)
target_include_directories(wal_kv
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(wal_kv
    PUBLIC Threads::Threads
)
wal_kv_enable_warnings(wal_kv)

if(WAL_KV_ENABLE_FAILPOINTS)
    target_compile_definitions(wal_kv PRIVATE WAL_KV_ENABLE_FAILPOINTS=1)
endif()

add_executable(wal-kv
    src/cli.cpp
)
target_compile_features(wal-kv PRIVATE cxx_std_17)
target_compile_definitions(wal-kv PRIVATE _FILE_OFFSET_BITS=64)
target_include_directories(wal-kv PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(wal-kv PRIVATE wal_kv)
wal_kv_enable_warnings(wal-kv)

if(WAL_KV_BUILD_DEMOS OR (WAL_KV_BUILD_TESTS AND BUILD_TESTING))
    add_subdirectory(demos)
endif()

if(WAL_KV_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()

if(WAL_KV_BUILD_TESTS AND BUILD_TESTING)
    add_subdirectory(tests)
endif()

install(
    TARGETS wal_kv
    EXPORT wal_kvTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
install(TARGETS wal-kv RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

set(wal_kv_cmake_directory "${CMAKE_INSTALL_LIBDIR}/cmake/wal_kv")
configure_package_config_file(
    cmake/wal_kvConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/wal_kvConfig.cmake"
    INSTALL_DESTINATION "${wal_kv_cmake_directory}"
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/wal_kvConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(
    EXPORT wal_kvTargets
    FILE wal_kvTargets.cmake
    NAMESPACE wal_kv::
    DESTINATION "${wal_kv_cmake_directory}"
)
install(
    FILES
        "${CMAKE_CURRENT_BINARY_DIR}/wal_kvConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/wal_kvConfigVersion.cmake"
    DESTINATION "${wal_kv_cmake_directory}"
)
install(
    FILES
        README.md
    DESTINATION "${CMAKE_INSTALL_DOCDIR}"
)
