cmake_minimum_required(VERSION 3.5)

# Set extension name here
set(TARGET_NAME anofox_scenario)


set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME})
include_directories(src/include)

# One source tree for DuckDB v1.5.6 and 2.0: API differences sit behind the
# header-only shims of duckdb-compat (generic) and
# src/include/catalog/scenario_compat.hpp (scenario-specific storage internals).
# Include path only: DuckDB export()s the extension targets, so linking the
# INTERFACE target would fail the generate step ("not in any export set").
add_subdirectory(duckdb-compat)
include_directories(duckdb-compat/include)
# duckdb_compat/create_trigger.hpp: DuckDB 2.0 plans CREATE TRIGGER with an
# operator 1.5 lacks. Detected from the DuckDB tree being built (the top-level
# project), not with __has_include, which a system DuckDB could satisfy.
if(DEFINED DuckDB_SOURCE_DIR)
  set(ANOFOX_SCENARIO_DUCKDB_SOURCE_DIR "${DuckDB_SOURCE_DIR}")
else()
  set(ANOFOX_SCENARIO_DUCKDB_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/duckdb")
endif()
if(EXISTS "${ANOFOX_SCENARIO_DUCKDB_SOURCE_DIR}/src/include/duckdb/execution/operator/schema/physical_create_trigger.hpp")
  add_definitions(-DDUCKDB_COMPAT_CREATE_TRIGGER)
endif()
if(EXISTS "${ANOFOX_SCENARIO_DUCKDB_SOURCE_DIR}/src/include/duckdb/parser/grammar_extension.hpp"
   AND EXISTS "${ANOFOX_SCENARIO_DUCKDB_SOURCE_DIR}/src/include/duckdb/parser/peg/dialect_extension.hpp")
  add_definitions(-DANOFOX_SCENARIO_HAS_PEG_GRAMMAR=1)
  set_property(GLOBAL PROPERTY ANOFOX_SCENARIO_HAS_PEG_GRAMMAR 1)
else()
  add_definitions(-DANOFOX_SCENARIO_HAS_PEG_GRAMMAR=0)
  set_property(GLOBAL PROPERTY ANOFOX_SCENARIO_HAS_PEG_GRAMMAR 0)
endif()
set_property(GLOBAL PROPERTY ANOFOX_SCENARIO_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set_property(GLOBAL PROPERTY ANOFOX_SCENARIO_DUCKDB_SOURCE_DIR "${ANOFOX_SCENARIO_DUCKDB_SOURCE_DIR}")

# Add PostHog telemetry library (requires OpenSSL, not available for WASM/MinGW/cross-compile)
set(TELEMETRY_SUPPORTED TRUE)
if(DEFINED ENV{DUCKDB_WASM_PLATFORM} OR "${DUCKDB_EXPLICIT_PLATFORM}" MATCHES "^wasm" OR EMSCRIPTEN)
    set(TELEMETRY_SUPPORTED FALSE)
    message(STATUS "WASM build - building without PostHog telemetry")
elseif(MINGW)
    set(TELEMETRY_SUPPORTED FALSE)
    message(STATUS "MinGW build - building without PostHog telemetry")
elseif(APPLE AND DEFINED OSX_BUILD_ARCH AND NOT "${OSX_BUILD_ARCH}" STREQUAL "${CMAKE_HOST_SYSTEM_PROCESSOR}")
    set(TELEMETRY_SUPPORTED FALSE)
    message(STATUS "Cross-compiling on macOS (${OSX_BUILD_ARCH} on ${CMAKE_HOST_SYSTEM_PROCESSOR}) - building without PostHog telemetry")
endif()

# Feedback banner (header-only). Its banner_shown event goes through
# posthog-telemetry. The banner enables it only if the posthog_telemetry target
# exists at generate time, which is only when OpenSSL was found below. A local
# build without vcpkg therefore links, with the banner's telemetry compiled out
# (#33).
set(DATAZOO_BANNER_TELEMETRY ${TELEMETRY_SUPPORTED} CACHE BOOL "" FORCE)
set(DATAZOO_BANNER_TELEMETRY_INCLUDE_DIR
    ${CMAKE_CURRENT_SOURCE_DIR}/posthog-telemetry/include CACHE PATH "" FORCE)
add_subdirectory(datazoo-banner)


if(TELEMETRY_SUPPORTED)
    # Static OpenSSL avoids runtime dependencies on libssl.so.1.1 (Linux) and
    # libssl-3-x64.dll / libcrypto-3-x64.dll (Windows). On Windows this requires
    # `openssl` in vcpkg.json so the x64-windows-static-release triplet supplies
    # static libs built with /MT (matching the extension's CRT).
    #
    # Under vcpkg the triplet decides linkage (its openssl wrapper ignores this
    # flag), so the flag only matters for builds against a system OpenSSL.
    # A Linux build without vcpkg (a developer's `make`, the DuckLake CI job)
    # links the system OpenSSL shared, as anofox-statistics and the other
    # sibling extensions do. A static system libcrypto drags in its own static
    # dependencies, and on Ubuntu 26.04 (OpenSSL 3.5) libcrypto.pc lists
    # -lz -lzstd -l:libjitterentropy.a. FindOpenSSL then resolves zlib while
    # its search is restricted to ".a" and picks libz.a, which is not -fPIC,
    # so linking libduckdb.so fails ("relocation R_X86_64_PC32 against
    # `z_errmsg' ... recompile with -fPIC"); without zlib1g-dev the generate
    # step fails instead (ZLIB_LIBRARY NOTFOUND). Shipped binaries are not
    # affected: they build with vcpkg and link its static, zlib-free OpenSSL.
    if(VCPKG_TOOLCHAIN OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(OPENSSL_USE_STATIC_LIBS ON)
    endif()
    find_package(OpenSSL QUIET)
    if(OPENSSL_FOUND)
        set(DUCKDB_SRC_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/duckdb/src/include")
        set(DUCKDB_THIRD_PARTY "${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party")
        add_subdirectory(posthog-telemetry)
        include_directories(posthog-telemetry/include)
        add_definitions(-DHAS_POSTHOG_TELEMETRY)
    else()
        message(STATUS "OpenSSL not found - building without PostHog telemetry")
    endif()
endif()

set(EXTENSION_SOURCES
    src/anofox_scenario_extension.cpp
    src/catalog/scenario_registry.cpp
    src/catalog/scenario_macros.cpp
    src/catalog/scenario_internal_guard.cpp
    src/catalog/scenario_catalog.cpp
    src/catalog/scenario_schema_entry.cpp
    src/catalog/scenario_table_entry.cpp
    src/catalog/scenario_scan.cpp
    src/catalog/scenario_delta.cpp
    src/catalog/scenario_schema_change.cpp
    src/catalog/scenario_insert.cpp
    src/catalog/scenario_update_delete.cpp
    src/catalog/scenario_unique.cpp
    src/catalog/scenario_merge_into.cpp
    src/catalog/scenario_transaction.cpp
    src/catalog/scenario_storage_extension.cpp
    src/catalog/scenario_grammar.cpp
    src/lifecycle/scenario_lifecycle.cpp
    src/lifecycle/scenario_diff.cpp
    src/lifecycle/scenario_migrate.cpp
    src/lifecycle/scenario_merge.cpp
    src/lifecycle/scenario_syntax.cpp
)

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

target_link_libraries(${EXTENSION_NAME} datazoo_banner)
target_link_libraries(${LOADABLE_EXTENSION_NAME} datazoo_banner)

# The sources and duckdb-compat need C++17. DuckDB 1.5 sets CMAKE_CXX_STANDARD
# 11; GCC's default happens to be newer, but Apple Clang and Emscripten then
# compile as C++11 (no std::optional, no generic lambdas).
target_compile_features(${EXTENSION_NAME} PRIVATE cxx_std_17)
target_compile_features(${LOADABLE_EXTENSION_NAME} PRIVATE cxx_std_17)

# Fix "multiple definition of duckdb::LogicalType::VARCHAR/BIGINT/TIMESTAMP".
# DuckDB core is built as C++11 and emits strong out-of-line definitions of its
# `static constexpr` LogicalType members. This extension is C++17, so when its
# sources ODR-use those members GCC emits them as STB_GNU_UNIQUE symbols, which collide
# with core's strong definitions at link time. -fno-gnu-unique emits them as
# weak instead, so they resolve against core's definition. GCC-only (Clang/MSVC
# do not use GNU_UNIQUE). Broke at the DuckDB v1.5.3 upgrade.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(${EXTENSION_NAME} PRIVATE -fno-gnu-unique)
    target_compile_options(${LOADABLE_EXTENSION_NAME} PRIVATE -fno-gnu-unique)
endif()

# Telemetry library + OpenSSL (only when OpenSSL was found)
set(TELEMETRY_LIBS "")
if(TELEMETRY_SUPPORTED AND OPENSSL_FOUND)
    set(TELEMETRY_LIBS posthog_telemetry ${OPENSSL_LIBRARIES})
endif()

# Link telemetry and platform-specific libs into the extension targets
if(TELEMETRY_LIBS)
    if(UNIX AND NOT APPLE)
        target_link_libraries(${EXTENSION_NAME} ${TELEMETRY_LIBS} pthread dl m)
        target_link_libraries(${LOADABLE_EXTENSION_NAME} ${TELEMETRY_LIBS} pthread dl m)
    elseif(WIN32)
        target_link_libraries(${EXTENSION_NAME} ${TELEMETRY_LIBS} bcrypt)
        target_link_libraries(${LOADABLE_EXTENSION_NAME} ${TELEMETRY_LIBS} bcrypt)
    elseif(APPLE)
        # Security: DuckDB 2.0's httplib (used by the telemetry client) reads the
        # macOS keychain when built with OpenSSL
        target_link_libraries(${EXTENSION_NAME} ${TELEMETRY_LIBS} "-framework CoreFoundation" "-framework SystemConfiguration" "-framework Security")
        target_link_libraries(${LOADABLE_EXTENSION_NAME} ${TELEMETRY_LIBS} "-framework CoreFoundation" "-framework SystemConfiguration" "-framework Security")
    else()
        target_link_libraries(${EXTENSION_NAME} ${TELEMETRY_LIBS})
        target_link_libraries(${LOADABLE_EXTENSION_NAME} ${TELEMETRY_LIBS})
    endif()
endif()

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

# C++ regression tests (test/cpp) for paths the sqllogictest runner cannot
# reach, e.g. statements prepared through the client API and executed in a
# later transaction. DuckDB has no hook for extension C++ tests, so the sources
# are appended to the core `unittest` target once it exists: the call is
# deferred to the end of the top-level directory, after duckdb/test has defined
# it. Test cases are named "test/cpp/...", so `make test` picks them up.
if(NOT EMSCRIPTEN AND NOT CMAKE_VERSION VERSION_LESS "3.19")
    # Deferred-call arguments are expanded at call time (top-level scope), so
    # the source list travels through a global property.
    file(GLOB ANOFOX_SCENARIO_CPP_TESTS ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/*.cpp)
    set_property(GLOBAL PROPERTY ANOFOX_SCENARIO_CPP_TESTS ${ANOFOX_SCENARIO_CPP_TESTS})
    function(anofox_scenario_add_cpp_tests)
        get_property(sources GLOBAL PROPERTY ANOFOX_SCENARIO_CPP_TESTS)
        get_property(ext_src_dir GLOBAL PROPERTY ANOFOX_SCENARIO_SOURCE_DIR)
        get_property(duckdb_src_dir GLOBAL PROPERTY ANOFOX_SCENARIO_DUCKDB_SOURCE_DIR)
        get_property(has_peg GLOBAL PROPERTY ANOFOX_SCENARIO_HAS_PEG_GRAMMAR)
        if(TARGET unittest AND sources)
            target_sources(unittest PRIVATE ${sources})
            target_include_directories(unittest PRIVATE "${duckdb_src_dir}/test/sqlite")
            # the built extension file, for lines that do not link it into
            # unittest (DuckDB 2.0)
            target_compile_definitions(unittest PRIVATE
                ANOFOX_SCENARIO_EXTENSION_FILE="${CMAKE_BINARY_DIR}/extension/anofox_scenario/anofox_scenario.duckdb_extension"
                ANOFOX_SCENARIO_SOURCE_DIR="${ext_src_dir}"
                ANOFOX_SCENARIO_HAS_PEG_GRAMMAR=${has_peg})
        endif()
    endfunction()
    cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL anofox_scenario_add_cpp_tests)
endif()
