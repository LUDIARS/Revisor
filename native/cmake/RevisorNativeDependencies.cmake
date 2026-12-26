# Dependencies of Revisor native. Every download is pinned by commit or by SHA-256.
#   - Lapilli native: the lib/lapilli submodule (the same commit the Node side pins). crypto on
#     (config encryption, GitHub App JWT), net on (HTTP server / clients; it fetches the pinned
#     Boost 1.87 headers, which also give Boost.Regex), one_shot on (claude -p / codex exec until
#     Nexus takes the launch over). It brings Lorica, nlohmann_json 3.11.3 and OpenSSL.
#   - Lorica: fetched here, before Lapilli takes the commit it pins, because Celeritas needs a newer one with the
#     contracts runtime.
#   - Portus: the lib/portus submodule. Only the chains (src/chain) and the service link (src/wire) use it.
#   - Celeritas: the lib/celeritas submodule, the link between services (src/wire).
#   - OpenSSL 3 or later.
#   - SQLite amalgamation 3.47.2 (the revisor.db state; same archive as Excubitor native).
# Boost's archive holds non-ASCII path names: configure under a UTF-8 locale (LANG=C.UTF-8),
# or CMake cannot extract it.
# FETCHCONTENT_SOURCE_DIR_<NAME> points a declaration at a local copy, as FetchContent allows.
include_guard(GLOBAL)
include(FetchContent)

set(REVISOR_LAPILLI_DIR "${CMAKE_CURRENT_LIST_DIR}/../../lib/lapilli/native" CACHE PATH
    "Lapilli native sources (default: the lib/lapilli submodule)")
if(NOT EXISTS "${REVISOR_LAPILLI_DIR}/CMakeLists.txt")
  message(FATAL_ERROR "Revisor native: ${REVISOR_LAPILLI_DIR} is missing; run `git submodule update --init lib/lapilli`")
endif()
find_package(Threads REQUIRED)
find_package(OpenSSL 3 REQUIRED)
set_property(TARGET OpenSSL::Crypto APPEND PROPERTY INTERFACE_COMPILE_DEFINITIONS OPENSSL_SUPPRESS_DEPRECATED)

# --- Lorica --------------------------------------------------------------------------------------
if(NOT TARGET Lorica::boundary)
  set(LORICA_BUILD_PROTECTION OFF CACHE BOOL "" FORCE)
  set(LORICA_BUILD_CONTRACTS ON CACHE BOOL "" FORCE)
  set(LORICA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(lorica
    GIT_REPOSITORY https://github.com/LUDIARS/Lorica.git
    GIT_TAG bf6e494bb709b9c567e1f73c40968e35553dffe1)
  FetchContent_MakeAvailable(lorica)
endif()

# --- Lapilli -------------------------------------------------------------------------------------
set(LAPILLI_NATIVE_CRYPTO ON CACHE BOOL "" FORCE)
set(LAPILLI_NATIVE_ONE_SHOT ON CACHE BOOL "" FORCE)
set(LAPILLI_NATIVE_NET ON CACHE BOOL "" FORCE)
set(LAPILLI_NATIVE_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${REVISOR_LAPILLI_DIR}" "${CMAKE_BINARY_DIR}/_deps/lapilli-build")
# Third-party headers are system headers (AIFormat RULE_CODE_CPP C4.3), so our warnings stop at them.
get_target_property(revisor_json_includes nlohmann_json INTERFACE_INCLUDE_DIRECTORIES)
set_target_properties(nlohmann_json PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${revisor_json_includes}")

# --- Portus (the chains of AIFormat protocol/stateful-process-chain.md) --------------------------
set(REVISOR_PORTUS_DIR "${CMAKE_CURRENT_LIST_DIR}/../../lib/portus/cpp" CACHE PATH
    "Portus C++ sources (default: the lib/portus submodule)")
if(NOT EXISTS "${REVISOR_PORTUS_DIR}/include/portus/chain_json.hpp")
  message(FATAL_ERROR "Revisor native: ${REVISOR_PORTUS_DIR} is missing or too old; run `git submodule update --init lib/portus`")
endif()
# Portus asks for an installed Lorica; answer with the one above.
file(WRITE "${CMAKE_BINARY_DIR}/find/lorica/LoricaConfig.cmake" "set(Lorica_FOUND TRUE)\n")
file(WRITE "${CMAKE_BINARY_DIR}/find/lorica/LoricaConfigVersion.cmake" "set(PACKAGE_VERSION_COMPATIBLE TRUE)\n")
set(Lorica_DIR "${CMAKE_BINARY_DIR}/find/lorica" CACHE PATH "" FORCE)
set(PORTUS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(PORTUS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(PORTUS_WITH_POSTGRES OFF CACHE STRING "" FORCE)
add_subdirectory("${REVISOR_PORTUS_DIR}" "${CMAKE_BINARY_DIR}/_deps/portus-build" EXCLUDE_FROM_ALL)

# --- Celeritas (the link between services) --------------------------------------------------------
set(REVISOR_CELERITAS_DIR "${CMAKE_CURRENT_LIST_DIR}/../../lib/celeritas" CACHE PATH
    "Celeritas sources (default: the lib/celeritas submodule)")
if(NOT EXISTS "${REVISOR_CELERITAS_DIR}/CMakeLists.txt")
  message(FATAL_ERROR "Revisor native: ${REVISOR_CELERITAS_DIR} is missing; run `git submodule update --init lib/celeritas`")
endif()
set(CELERITAS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CELERITAS_BUILD_BENCH OFF CACHE BOOL "" FORCE)
add_subdirectory("${REVISOR_CELERITAS_DIR}" "${CMAKE_BINARY_DIR}/_deps/celeritas-build" EXCLUDE_FROM_ALL)

# --- Boost.Regex (header-only in 1.87, from the Boost headers Lapilli fetched) -----------------
add_library(vendor_boost_regex INTERFACE)
target_link_libraries(vendor_boost_regex INTERFACE lapilli_boost)
target_compile_definitions(vendor_boost_regex INTERFACE BOOST_REGEX_NO_LIB)

# --- SQLite ------------------------------------------------------------------------------------
# Used from stage 3 (state DB). REVISOR_NATIVE_SQLITE=OFF builds stages 0-2 without the download.
option(REVISOR_NATIVE_SQLITE "Fetch and build SQLite (stage 3 onwards)" ON)
# A development build on a machine that cannot download uses the system SQLite and zlib instead of
# the pinned sources. Releases and CI keep this OFF.
option(REVISOR_NATIVE_SYSTEM_SQLITE "Use the system SQLite and zlib (development builds only)" OFF)
if(REVISOR_NATIVE_SQLITE AND REVISOR_NATIVE_SYSTEM_SQLITE)
find_package(SQLite3 REQUIRED)
find_package(ZLIB REQUIRED)
add_library(vendor_sqlite INTERFACE)
target_link_libraries(vendor_sqlite INTERFACE SQLite::SQLite3)
add_library(vendor_zlib INTERFACE)
target_link_libraries(vendor_zlib INTERFACE ZLIB::ZLIB)
elseif(REVISOR_NATIVE_SQLITE)
FetchContent_Declare(revisor_sqlite
  URL https://www.sqlite.org/2024/sqlite-amalgamation-3470200.zip
  URL_HASH SHA256=aa73d8748095808471deaa8e6f34aa700e37f2f787f4425744f53fdd15a89c40)
FetchContent_MakeAvailable(revisor_sqlite)
add_library(vendor_sqlite STATIC "${revisor_sqlite_SOURCE_DIR}/sqlite3.c")
target_include_directories(vendor_sqlite SYSTEM PUBLIC "${revisor_sqlite_SOURCE_DIR}")
target_compile_definitions(vendor_sqlite PRIVATE SQLITE_DQS=0 SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION)
if(NOT WIN32)
  target_link_libraries(vendor_sqlite PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
endif()
endif()

# --- zlib --------------------------------------------------------------------------------------
# gzip for the pull_request_blobs bodies (stage 3). Only the deflate / inflate sources are built.
# Node bundles Chromium's zlib, so the compressed bytes differ while the decoded text, its SHA-256
# and length match (spec/plan/native-migration.md, known differences). Built with SQLite.
if(REVISOR_NATIVE_SQLITE AND NOT REVISOR_NATIVE_SYSTEM_SQLITE)
FetchContent_Declare(revisor_zlib
  URL https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz
  URL_HASH SHA256=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
  SOURCE_SUBDIR revisor-builds-its-own)
FetchContent_MakeAvailable(revisor_zlib)
add_library(vendor_zlib STATIC
  "${revisor_zlib_SOURCE_DIR}/adler32.c"
  "${revisor_zlib_SOURCE_DIR}/crc32.c"
  "${revisor_zlib_SOURCE_DIR}/deflate.c"
  "${revisor_zlib_SOURCE_DIR}/inflate.c"
  "${revisor_zlib_SOURCE_DIR}/inftrees.c"
  "${revisor_zlib_SOURCE_DIR}/inffast.c"
  "${revisor_zlib_SOURCE_DIR}/trees.c"
  "${revisor_zlib_SOURCE_DIR}/zutil.c")
target_include_directories(vendor_zlib SYSTEM PUBLIC "${revisor_zlib_SOURCE_DIR}")
if(MSVC)
  target_compile_definitions(vendor_zlib PRIVATE _CRT_SECURE_NO_DEPRECATE _CRT_NONSTDC_NO_DEPRECATE)
else()
  target_compile_definitions(vendor_zlib PRIVATE HAVE_UNISTD_H)
endif()
endif()
