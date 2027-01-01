cmake_minimum_required(VERSION 3.20)
project(CloudRedirect LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra)
endif()

# ── Read version from Version.props ─────────────────────────────────────
file(READ "${CMAKE_SOURCE_DIR}/Version.props" VERSION_PROPS_CONTENT)
string(REGEX MATCH "<ReleaseVersion>([^<]+)</ReleaseVersion>" _ "${VERSION_PROPS_CONTENT}")
set(CR_RELEASE_VERSION "${CMAKE_MATCH_1}")
if(NOT DEFINED CR_PRERELEASE)
    string(REGEX MATCH "<ReleasePrerelease>([^<]*)</ReleasePrerelease>" _ "${VERSION_PROPS_CONTENT}")
    set(CR_PRERELEASE "${CMAKE_MATCH_1}")
endif()

if(NOT CR_RELEASE_VERSION)
    set(CR_RELEASE_VERSION "0.0.0")
endif()
set(CR_RELEASE_VERSION "${CR_RELEASE_VERSION}${CR_PRERELEASE}")

# ── Generate version string with git SHA ────────────────────────────────
# Release builds may pass -DCR_GIT_SHA to pin the build id (e.g. when the build
# runs in a sandbox whose worktree shows spurious eol-only diffs).
if(NOT DEFINED CR_GIT_SHA)
    execute_process(
        COMMAND git rev-parse --short=7 HEAD
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_SHA
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE GIT_RESULT
    )
    if(NOT GIT_RESULT EQUAL 0)
        set(GIT_SHA "unknown")
    endif()

    execute_process(
        COMMAND git status --porcelain
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_STATUS
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(GIT_STATUS)
        set(GIT_SHA "${GIT_SHA}-dirty")
    endif()
else()
    set(GIT_SHA "${CR_GIT_SHA}")
endif()

set(CR_SO_VERSION "${CR_RELEASE_VERSION}+${GIT_SHA}")

# ── Common sources (platform-agnostic) ──────────────────────────────────

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/manifest_recovery_tests.cpp)
    add_executable(manifest_recovery_tests
        tests/manifest_recovery_tests.cpp
        src/common/app_state.cpp
        src/common/manifest_store.cpp
        src/common/token_store.cpp
        src/common/local_metadata_store.cpp
        src/common/local_storage.cpp
        src/common/coop_yield.cpp
        src/common/json.cpp
        src/common/cloud_paths.cpp
        src/platform/linux/platform_linux.cpp
    )
    target_include_directories(manifest_recovery_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(manifest_recovery_tests PRIVATE pthread dl)
    add_test(NAME manifest_recovery_tests COMMAND manifest_recovery_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/provider_http_tests.cpp)
    add_executable(provider_http_tests
        tests/provider_http_tests.cpp
        src/common/cloud_provider_base.cpp
        src/providers/google_drive.cpp
        src/providers/onedrive.cpp
        src/providers/s3_provider.cpp
        src/providers/r2_provider.cpp
        src/common/sigv4.cpp
        src/common/sha256_hmac.cpp
        src/common/json.cpp
        src/platform/linux/http_util.cpp
    )
    target_include_directories(provider_http_tests PRIVATE src/common src/providers src/platform/linux)
    target_link_libraries(provider_http_tests PRIVATE pthread dl)
    add_test(NAME provider_http_tests COMMAND provider_http_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/legacy_cleanup_tests.cpp)
    add_executable(legacy_cleanup_tests
        tests/legacy_cleanup_tests.cpp
        src/common/legacy_metadata_cleanup.cpp
        src/platform/linux/platform_linux.cpp
    )
    target_include_directories(legacy_cleanup_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(legacy_cleanup_tests PRIVATE pthread dl)
    add_test(NAME legacy_cleanup_tests COMMAND legacy_cleanup_tests)
endif()

set(COMMON_SOURCES
    src/common/protobuf.cpp
    src/common/json.cpp
    src/common/coop_yield.cpp
    src/common/vdf.cpp
    src/common/remotecache_repair.cpp
    src/common/manifest_store.cpp
    src/common/app_state.cpp
    src/common/token_store.cpp
    src/common/batch_tracker.cpp
    src/common/cloud_staging.cpp
    src/common/pending_ops_journal.cpp
    src/common/rpc_handlers.cpp
    src/common/batch_merge.cpp
    src/common/cloud_work_queue.cpp
    src/common/cloud_storage.cpp
    src/common/cloud_paths.cpp
    src/common/provider_token_path.cpp
    src/common/local_storage.cpp
    src/common/local_metadata_store.cpp
    src/common/legacy_metadata_cleanup.cpp
    src/common/cli.cpp
    src/common/cloud_provider_base.cpp
    src/common/sigv4.cpp
    src/common/sha256_hmac.cpp
    src/common/autocloud_scan.cpp
    src/common/steam_kv_injector.cpp
    src/common/metadata_sync.cpp
    src/common/stats_store.cpp
    src/common/stats_handlers.cpp
    src/common/miniz.c
    src/common/miniz_tdef.c
    src/common/miniz_tinfl.c
    src/common/miniz_zip.c
)

# ── Platform-specific sources ───────────────────────────────────────────

set(PROVIDER_SOURCES
    src/providers/google_drive.cpp
    src/providers/onedrive.cpp
    src/providers/local_disk_provider.cpp
    src/providers/s3_provider.cpp
    src/providers/r2_provider.cpp
)

set(PLATFORM_SOURCES
    src/platform/linux/init.cpp
    src/platform/linux/vtable_hook.cpp
    src/platform/linux/cloud_hooks.cpp
    src/platform/linux/cloud_intercept.cpp
    src/platform/linux/stats_hooks.cpp
    src/platform/linux/stats_eligibility.cpp
    src/platform/linux/gamesplayed_hook.cpp
    src/platform/linux/live_playtime.cpp
    src/platform/linux/http_transport_linux.cpp
    src/platform/linux/token_store_linux.cpp
    src/platform/linux/log.cpp
    src/platform/linux/http_server.cpp
    src/platform/linux/http_util.cpp
    src/platform/linux/platform_linux.cpp
    src/platform/linux/file_util.cpp
)

# ── Build target ────────────────────────────────────────────────────────

# Bundled miniz is upstream code: keep its warnings out of our build log.
set_source_files_properties(
    src/common/miniz.c src/common/miniz_tdef.c
    src/common/miniz_tinfl.c src/common/miniz_zip.c
    PROPERTIES COMPILE_OPTIONS "-w")

add_library(cloud_redirect SHARED
    ${COMMON_SOURCES}
    ${PLATFORM_SOURCES}
    ${PROVIDER_SOURCES}
)

set_target_properties(cloud_redirect PROPERTIES PREFIX "")

target_include_directories(cloud_redirect PRIVATE
    src/common
    src/providers
)

target_compile_definitions(cloud_redirect PRIVATE
    MINIZ_NO_STDIO
    CR_VERSION_STRING="${CR_SO_VERSION}"
    CR_RELEASE_VERSION="${CR_RELEASE_VERSION}"
)

target_include_directories(cloud_redirect PRIVATE src/platform/linux)
target_link_libraries(cloud_redirect PRIVATE dl pthread)
# Hide symbols so the LD_PRELOADed .so cannot interpose on the Steam runtime
# (leaked curl/OpenSSL/libstdc++ symbols abort Steam's own callers).
target_compile_options(cloud_redirect PRIVATE -fvisibility=hidden)
set_target_properties(cloud_redirect PROPERTIES C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden)
target_link_options(cloud_redirect PRIVATE -Wl,--exclude-libs,ALL)
target_link_options(cloud_redirect PRIVATE
    -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux/exports.map)
# 64-bit e o padrao; LINUX_32BIT=ON so para o build local 32-bit (build.sh)
# Match Steam's pre-C++11 ABI
target_compile_definitions(cloud_redirect PRIVATE _GLIBCXX_USE_CXX11_ABI=0 _FILE_OFFSET_BITS=64)
if(LINUX_32BIT)
    target_compile_options(cloud_redirect PRIVATE -m32)
    target_link_options(cloud_redirect PRIVATE -m32)
    target_link_libraries(cloud_redirect PRIVATE atomic)
    # Fix multilib include path for i686 libstdc++ headers on Fedora
    # Try to detect GCC version for correct path
    execute_process(
        COMMAND ${CMAKE_CXX_COMPILER} -dumpversion
        OUTPUT_VARIABLE GCC_VERSION
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    string(REGEX MATCH "^[0-9]+" GCC_MAJOR "${GCC_VERSION}")
    target_include_directories(cloud_redirect SYSTEM BEFORE PRIVATE
        /usr/include/c++/${GCC_MAJOR}/i686-redhat-linux
    )
elseif(CMAKE_SIZEOF_VOID_P EQUAL 4)
    # Cross-compiling 32-bit on 64-bit: find the multilib atomic
    find_library(LIBATOMIC_32 NAMES atomic
        PATHS /usr/lib/gcc/x86_64-redhat-linux/16/32
              /usr/lib/gcc/x86_64-redhat-linux/14/32
              /usr/lib/gcc/x86_64-linux-gnu/13/32
              /usr/lib/gcc/x86_64-linux-gnu/12/32
              /usr/lib/gcc/x86_64-linux-gnu/11/32
              /usr/lib/i386-linux-gnu
              /usr/lib32
        NO_DEFAULT_PATH)
    if(LIBATOMIC_32)
        target_link_libraries(cloud_redirect PRIVATE ${LIBATOMIC_32})
    else()
        target_link_libraries(cloud_redirect PRIVATE atomic)
    endif()
endif()
# Strip in release
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    target_link_options(cloud_redirect PRIVATE -s)
endif()

# CLI wrapper (32-bit loader for cloud_redirect.so)
add_executable(cloud_redirect_cli
    src/platform/linux/cli_main.cpp
)
target_link_libraries(cloud_redirect_cli PRIVATE dl)
if(LINUX_32BIT)
    target_compile_options(cloud_redirect_cli PRIVATE -m32)
    target_link_options(cloud_redirect_cli PRIVATE -m32)
endif()
add_dependencies(cloud_redirect_cli cloud_redirect)
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    target_link_options(cloud_redirect_cli PRIVATE -s)
endif()

# ── Tests ───────────────────────────────────────────────────────────────

enable_testing()

add_test(NAME cli_packaging_test
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/cli_packaging_test.sh)
add_test(NAME cli_folder_provider_test
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/cli_folder_provider_test.sh
                 $<TARGET_FILE:cloud_redirect_cli>)
add_test(NAME pin_client_test
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/pin_client_test.sh)
add_test(NAME slssteam_run_test
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/slssteam_run_test.sh)
add_executable(cloud_paths_tests test/cloud_paths_tests.cpp
    src/common/cloud_paths.cpp)
target_include_directories(cloud_paths_tests PRIVATE src/common)
add_test(NAME cloud_paths_tests COMMAND cloud_paths_tests)

add_executable(provider_config_tests test/provider_config_tests.cpp
    src/common/provider_token_path.cpp src/common/json.cpp)
target_include_directories(provider_config_tests PRIVATE src/common)
target_compile_definitions(provider_config_tests PRIVATE _GLIBCXX_USE_CXX11_ABI=0)
if(LINUX_32BIT)
    target_compile_options(provider_config_tests PRIVATE -m32)
    target_link_options(provider_config_tests PRIVATE -m32)
endif()
add_test(NAME provider_config_tests COMMAND provider_config_tests)

foreach(target linux_stats_scope_tests linux_stats_no_bridge_tests)
    add_executable(${target} test/linux_stats_scope_tests.cpp
        src/platform/linux/stats_hooks.cpp src/platform/linux/stats_eligibility.cpp
        src/common/protobuf.cpp src/common/metadata_sync.cpp src/platform/linux/log.cpp)
    target_include_directories(${target} PRIVATE src/common src/platform/linux)
    target_link_libraries(${target} PRIVATE dl pthread)
    target_link_options(${target} PRIVATE -rdynamic)
    add_test(NAME ${target} COMMAND ${target})
endforeach()
target_compile_definitions(linux_stats_scope_tests PRIVATE STATS_TEST_WITH_BRIDGE)
add_executable(linux_stats_archive_tests test/linux_stats_archive_tests.cpp
    src/common/stats_store.cpp src/common/json.cpp src/common/vdf.cpp
    src/common/metadata_sync.cpp src/platform/linux/log.cpp src/platform/linux/file_util.cpp
    src/platform/linux/platform_linux.cpp)
target_include_directories(linux_stats_archive_tests PRIVATE src/common src/platform/linux)
target_link_libraries(linux_stats_archive_tests PRIVATE pthread dl)
add_test(NAME linux_stats_archive_tests COMMAND linux_stats_archive_tests)
add_executable(linux_lua_discovery_tests
    test/linux_lua_discovery_tests.cpp
)
target_include_directories(linux_lua_discovery_tests PRIVATE src/platform/linux)
add_test(NAME linux_lua_discovery_tests COMMAND linux_lua_discovery_tests)

add_executable(linux_init_stop_tests
    test/linux_init_stop_tests.cpp
)
target_include_directories(linux_init_stop_tests PRIVATE src/platform/linux)
target_link_libraries(linux_init_stop_tests PRIVATE pthread)
add_test(NAME linux_init_stop_tests COMMAND linux_init_stop_tests)

add_executable(linux_late_discovery_queue_tests
    test/linux_late_discovery_queue_tests.cpp
)
target_include_directories(linux_late_discovery_queue_tests PRIVATE src/platform/linux)
target_link_libraries(linux_late_discovery_queue_tests PRIVATE pthread)
add_test(NAME linux_late_discovery_queue_tests COMMAND linux_late_discovery_queue_tests)

add_test(NAME diagnose_privacy_test
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/diagnose_privacy_test.sh
                 ${CMAKE_SOURCE_DIR}/scripts/diagnose.sh)

# The harness compiles 32-bit interposers and preloads the built library;
# only meaningful in the container build.
if(LINUX_32BIT)
    add_test(NAME linux_init_join_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/test/linux_init_join_test.sh
                     $<TARGET_FILE:cloud_redirect>)
endif()

# Cada suite de tests/ e opcional e independente: um arquivo ausente nao desliga as demais.
add_compile_definitions(CR_RELEASE_VERSION="${CR_RELEASE_VERSION}")
if(EXISTS ${CMAKE_SOURCE_DIR}/tests/sigv4_tests.cpp)
    add_executable(sigv4_tests
        tests/sigv4_tests.cpp
        src/common/sigv4.cpp
        src/common/sha256_hmac.cpp
    )
    target_include_directories(sigv4_tests PRIVATE src/common)
    add_test(NAME sigv4_tests COMMAND sigv4_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/batch_merge_tests.cpp)
    add_executable(batch_merge_tests
        tests/batch_merge_tests.cpp
        src/common/batch_merge.cpp
        src/common/cloud_paths.cpp
    )
    target_include_directories(batch_merge_tests PRIVATE src/common)
    add_test(NAME batch_merge_tests COMMAND batch_merge_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/rpc_handlers_tests.cpp)
    add_executable(rpc_handlers_tests
        tests/rpc_handlers_tests.cpp
        src/common/rpc_handlers.cpp
        src/common/batch_tracker.cpp
        src/common/batch_merge.cpp
        src/common/cloud_paths.cpp
        src/common/protobuf.cpp
        src/common/coop_yield.cpp
        src/platform/linux/http_util.cpp
        src/platform/linux/platform_linux.cpp
    )
    target_include_directories(rpc_handlers_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(rpc_handlers_tests PRIVATE pthread dl)
    add_test(NAME rpc_handlers_tests COMMAND rpc_handlers_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/cloud_work_queue_tests.cpp)
    add_executable(cloud_work_queue_tests
        tests/cloud_work_queue_tests.cpp
        src/common/cloud_work_queue.cpp
    )
    target_include_directories(cloud_work_queue_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(cloud_work_queue_tests PRIVATE pthread dl)
    add_test(NAME cloud_work_queue_tests COMMAND cloud_work_queue_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/remotecache_repair_tests.cpp)
    add_executable(remotecache_repair_tests
        tests/remotecache_repair_tests.cpp
        src/common/remotecache_repair.cpp
        src/common/vdf.cpp
    )
    target_include_directories(remotecache_repair_tests PRIVATE src/common)
    add_test(NAME remotecache_repair_tests COMMAND remotecache_repair_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/autocloud_scan_tests.cpp)
    add_executable(autocloud_scan_tests
        tests/autocloud_scan_tests.cpp
        src/common/autocloud_scan.cpp
        src/common/cloud_paths.cpp
        src/common/json.cpp
        src/common/vdf.cpp
        src/platform/linux/platform_linux.cpp
    )
    target_include_directories(autocloud_scan_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(autocloud_scan_tests PRIVATE pthread dl)
    add_test(NAME autocloud_scan_tests COMMAND autocloud_scan_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/local_state_tests.cpp)
    add_executable(local_state_tests
        tests/local_state_tests.cpp
        src/common/app_state.cpp
        src/common/manifest_store.cpp
        src/common/local_storage.cpp
        src/common/local_metadata_store.cpp
        src/common/coop_yield.cpp
        src/common/json.cpp
        src/common/cloud_paths.cpp
        src/platform/linux/platform_linux.cpp
    )
    target_include_directories(local_state_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(local_state_tests PRIVATE pthread dl)
    add_test(NAME local_state_tests COMMAND local_state_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/stats_store_tests.cpp)
    add_executable(stats_store_tests
        tests/stats_store_tests.cpp
        src/common/stats_store.cpp
        src/common/metadata_sync.cpp
        src/common/json.cpp
        src/common/vdf.cpp
        src/common/cloud_paths.cpp
        src/platform/linux/platform_linux.cpp
    )
    target_include_directories(stats_store_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(stats_store_tests PRIVATE pthread dl)
    add_test(NAME stats_store_tests COMMAND stats_store_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/stats_handlers_tests.cpp)
    add_executable(stats_handlers_tests
        tests/stats_handlers_tests.cpp
        src/common/stats_handlers.cpp
        src/common/stats_store.cpp
        src/common/metadata_sync.cpp
        src/common/json.cpp
        src/common/vdf.cpp
        src/common/protobuf.cpp
        src/common/cloud_paths.cpp
        src/platform/linux/platform_linux.cpp
    )
    target_include_directories(stats_handlers_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(stats_handlers_tests PRIVATE pthread dl)
    add_test(NAME stats_handlers_tests COMMAND stats_handlers_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/token_store_linux_tests.cpp)
    add_executable(token_store_linux_tests
        tests/token_store_linux_tests.cpp
        src/platform/linux/token_store_linux.cpp
        src/platform/linux/platform_linux.cpp
    )
    target_include_directories(token_store_linux_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(token_store_linux_tests PRIVATE pthread dl)
    add_test(NAME token_store_linux_tests COMMAND token_store_linux_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/http_transport_linux_tests.cpp)
    add_executable(http_transport_linux_tests
        tests/http_transport_linux_tests.cpp
        src/platform/linux/http_transport_linux.cpp
        src/platform/linux/platform_linux.cpp
    )
    target_include_directories(http_transport_linux_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(http_transport_linux_tests PRIVATE pthread dl)
    add_test(NAME http_transport_linux_tests COMMAND http_transport_linux_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/local_storage_tests.cpp)
    add_executable(local_storage_tests
        tests/local_storage_tests.cpp
        src/common/local_storage.cpp
        src/common/autocloud_scan.cpp
        src/common/cloud_paths.cpp
        src/common/json.cpp
        src/common/vdf.cpp
        src/platform/linux/platform_linux.cpp
    )
    target_compile_definitions(local_storage_tests PRIVATE CLOUDREDIRECT_TESTING)
    target_include_directories(local_storage_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(local_storage_tests PRIVATE pthread dl)
    add_test(NAME local_storage_tests COMMAND local_storage_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/vtable_hook_tests.cpp)
    add_library(steamclient_stub SHARED tests/steamclient_stub.cpp)
    set_target_properties(steamclient_stub PROPERTIES OUTPUT_NAME steamclient PREFIX "" SUFFIX ".so")
    add_executable(vtable_hook_tests
        tests/vtable_hook_tests.cpp
        src/platform/linux/vtable_hook.cpp
    )
    add_dependencies(vtable_hook_tests steamclient_stub)
    target_compile_definitions(vtable_hook_tests PRIVATE STEAMCLIENT_STUB_PATH="$<TARGET_FILE:steamclient_stub>")
    target_include_directories(vtable_hook_tests PRIVATE src/common src/platform/linux)
    target_link_libraries(vtable_hook_tests PRIVATE pthread dl)
    add_test(NAME vtable_hook_tests COMMAND vtable_hook_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/parser_tests.cpp)
    add_executable(parser_tests
        tests/parser_tests.cpp
        src/common/vdf.cpp
        src/common/json.cpp
        src/common/cloud_paths.cpp
    )
    target_include_directories(parser_tests PRIVATE src/common)
    add_test(NAME parser_tests COMMAND parser_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/sha256_tests.cpp)
    add_executable(sha256_tests
        tests/sha256_tests.cpp
        src/common/sha256_hmac.cpp
    )
    target_include_directories(sha256_tests PRIVATE src/common)
    add_test(NAME sha256_tests COMMAND sha256_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/cloud_rpc_utils_tests.cpp)
    add_executable(cloud_rpc_utils_tests
        tests/cloud_rpc_utils_tests.cpp
        src/common/protobuf.cpp
    )
    target_include_directories(cloud_rpc_utils_tests PRIVATE src/common)
    add_test(NAME cloud_rpc_utils_tests COMMAND cloud_rpc_utils_tests)
endif()

set(CLOUD_STORAGE_TEST_SOURCES
    src/common/cloud_work_queue.cpp
    src/common/cloud_storage.cpp
    src/common/cloud_paths.cpp
    src/common/provider_token_path.cpp
    src/common/local_storage.cpp
    src/common/local_metadata_store.cpp
    src/common/legacy_metadata_cleanup.cpp
    src/common/manifest_store.cpp
    src/common/app_state.cpp
    src/common/coop_yield.cpp
    src/common/token_store.cpp
    src/common/cloud_staging.cpp
    src/common/pending_ops_journal.cpp
    src/common/json.cpp
    src/common/cloud_provider_base.cpp
    src/common/sigv4.cpp
    src/common/sha256_hmac.cpp
    src/common/autocloud_scan.cpp
    src/common/vdf.cpp
    src/common/miniz.c
    src/common/miniz_tdef.c
    src/common/miniz_tinfl.c
    src/common/miniz_zip.c
    src/providers/google_drive.cpp
    src/providers/onedrive.cpp
    src/providers/local_disk_provider.cpp
    src/providers/s3_provider.cpp
    src/providers/r2_provider.cpp
)
set(CLOUD_STORAGE_TEST_PLATFORM_SOURCES
    src/platform/linux/log.cpp
    src/platform/linux/platform_linux.cpp
    src/platform/linux/http_util.cpp
    src/platform/linux/http_server.cpp
    src/platform/linux/file_util.cpp
    src/platform/linux/http_transport_linux.cpp
    src/platform/linux/token_store_linux.cpp
)

foreach(_cloud_test cloud_storage_staging_tests cloud_storage_tests)
    if(EXISTS ${CMAKE_SOURCE_DIR}/tests/${_cloud_test}.cpp)
        add_executable(${_cloud_test}
            tests/${_cloud_test}.cpp
            ${CLOUD_STORAGE_TEST_SOURCES}
            ${CLOUD_STORAGE_TEST_PLATFORM_SOURCES}
        )
        target_include_directories(${_cloud_test} PRIVATE src/common src/providers src/testutil src/platform/linux)
        target_link_libraries(${_cloud_test} PRIVATE pthread dl)
        add_test(NAME ${_cloud_test} COMMAND ${_cloud_test})
    endif()
endforeach()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/pending_ops_journal_tests.cpp)
    add_executable(pending_ops_journal_tests
        tests/pending_ops_journal_tests.cpp
        src/common/pending_ops_journal.cpp
        src/common/json.cpp
    )
    target_include_directories(pending_ops_journal_tests PRIVATE src/common src/platform/linux)
    target_sources(pending_ops_journal_tests PRIVATE src/platform/linux/log.cpp src/platform/linux/platform_linux.cpp)
    add_test(NAME pending_ops_journal_tests COMMAND pending_ops_journal_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/steam_prologue_tests.cpp)
    add_executable(steam_prologue_tests
        tests/steam_prologue_tests.cpp
    )
    target_include_directories(steam_prologue_tests PRIVATE src/common)
    add_test(NAME steam_prologue_tests COMMAND steam_prologue_tests)
endif()

