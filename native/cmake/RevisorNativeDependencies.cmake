# Dependencies of Revisor native. Every download is pinned by commit or by SHA-256.
#   - Lapilli native: the lib/lapilli submodule (the same commit the Node side pins). crypto on
#     (config encryption, GitHub App JWT), net on (HTTP server / clients; it fetches the pinned
#     Boost 1.87 headers, which also give Boost.Regex), one_shot on (claude -p / codex exec until
#     Nexus takes the launch over). It brings Lorica, nlohmann_json 3.11.3 and OpenSSL.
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
set(LAPILLI_NATIVE_CRYPTO ON CACHE BOOL "" FORCE)
set(LAPILLI_NATIVE_ONE_SHOT ON CACHE BOOL "" FORCE)
set(LAPILLI_NATIVE_NET ON CACHE BOOL "" FORCE)
set(LAPILLI_NATIVE_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${REVISOR_LAPILLI_DIR}" "${CMAKE_BINARY_DIR}/_deps/lapilli-build")

# --- Boost.Regex (header-only in 1.87, from the Boost headers Lapilli fetched) -----------------
add_library(revisor_boost_regex INTERFACE)
target_link_libraries(revisor_boost_regex INTERFACE lapilli_boost)
target_compile_definitions(revisor_boost_regex INTERFACE BOOST_REGEX_NO_LIB)

# --- SQLite ------------------------------------------------------------------------------------
# Used from stage 3 (state DB). REVISOR_NATIVE_SQLITE=OFF builds stages 0-2 without the download.
option(REVISOR_NATIVE_SQLITE "Fetch and build SQLite (stage 3 onwards)" ON)
if(REVISOR_NATIVE_SQLITE)
FetchContent_Declare(revisor_sqlite
  URL https://www.sqlite.org/2024/sqlite-amalgamation-3470200.zip
  URL_HASH SHA256=aa73d8748095808471deaa8e6f34aa700e37f2f787f4425744f53fdd15a89c40)
FetchContent_MakeAvailable(revisor_sqlite)
add_library(revisor_sqlite STATIC "${revisor_sqlite_SOURCE_DIR}/sqlite3.c")
target_include_directories(revisor_sqlite SYSTEM PUBLIC "${revisor_sqlite_SOURCE_DIR}")
target_compile_definitions(revisor_sqlite PRIVATE SQLITE_DQS=0 SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION)
if(NOT WIN32)
  target_link_libraries(revisor_sqlite PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
endif()
endif()
