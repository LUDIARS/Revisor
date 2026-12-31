# Revisor native (C++): the C++ port of Revisor, built beside the Node version.
# Migration plan: spec/plan/native-migration.md. Stage 0 is this base and the parity harness;
# stage 1 ports the pure decision logic (leakage, change classification, host policy, ...).
#
# Targets:
#   revisor_native_common   JS-compatible RegExp and value helpers (static)
#   revisor_native_logic    the ported pure functions (static)
#   revisor_native_cli      the CLI commands (stage 2): config store, loopback API client, local PRs
#   revisor                 the native CLI (src/cli.mjs)
#   revisor-native          `version`, `eval` (parity scripts feed it JSON vectors), `store` (store-parity.mjs)
#   revisor_native_test_*   unit tests (ctest)
cmake_minimum_required(VERSION 3.24)
project(RevisorNative VERSION 0.1.0 LANGUAGES C CXX)

# The C++ standard and the warnings of every LUDIARS C++ repository (AIFormat RULE_CODE_CPP C4.1-C4.3).
# A synced copy: change it in AIFormat, not here. It comes before every target.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/LudiarsCxxBaseline.cmake")
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

option(REVISOR_NATIVE_TESTS "Build the Revisor native tests" ON)
# Every target gets coverage, ASan and UBSan, dependencies included, so this comes before all of them.
option(REVISOR_NATIVE_FUZZ "Build the libFuzzer entries in fuzz/ (Clang only)" OFF)
if(REVISOR_NATIVE_FUZZ)
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR NOT CMAKE_C_COMPILER_ID STREQUAL "Clang" OR MSVC)
    message(FATAL_ERROR "REVISOR_NATIVE_FUZZ needs Clang (libFuzzer) for C and C++")
  endif()
  add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/RevisorNativeDependencies.cmake")

function(revisor_configure_target target)
  target_link_libraries(${target} PUBLIC ludiars_cxx_usage PRIVATE ludiars_cxx_warnings)
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  if(MSVC)
    target_compile_options(${target} PRIVATE /bigobj)
    target_compile_definitions(${target} PRIVATE _WIN32_WINNT=0x0A00 UNICODE _UNICODE)
  endif()
  ludiars_cxx_mark_warnings_compliant(${target})
  lorica_harden_target(${target})
endfunction()

# Windows has no rpath: the contracts runtime of Lorica (a DLL) goes beside the executable. Without it the process
# stops at its start with a dialog.
function(revisor_place_runtime_dlls target)
  if(WIN32)
    add_custom_command(TARGET ${target} POST_BUILD COMMAND_EXPAND_LISTS
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_RUNTIME_DLLS:${target}> $<TARGET_FILE_DIR:${target}>)
  endif()
endfunction()

# What differs between Windows and the POSIX systems is one source file per side (<name>_win.cpp,
# <name>_posix.cpp), picked here.
if(WIN32)
  set(REVISOR_PLATFORM win)
else()
  set(REVISOR_PLATFORM posix)
endif()
add_library(revisor_native_common STATIC
  src/common/js_date.cpp
  src/common/js_regex.cpp
  src/common/js_string.cpp
  src/common/js_ops.cpp
  src/common/js_json.cpp
  src/common/node_path.cpp
  src/common/node_process_${REVISOR_PLATFORM}.cpp
  $<$<PLATFORM_ID:Windows>:src/common/win32_text.cpp>)
target_include_directories(revisor_native_common PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(revisor_native_common PUBLIC Lapilli::core PRIVATE vendor_boost_regex)
revisor_configure_target(revisor_native_common)

# Stage 1: pure decision logic (no I/O). Each file names the Node module it ports.
add_library(revisor_native_logic STATIC
  src/logic/leakage.cpp
  src/logic/leak_exclusions.cpp
  src/logic/native_languages.cpp
  src/logic/change_classification.cpp
  src/logic/host_policy.cpp
  src/logic/host_identifiers.cpp
  src/logic/unified_diff.cpp
  src/logic/confidential_terms.cpp
  src/logic/external_verification.cpp
  src/logic/human_decision.cpp
  src/logic/review_plan.cpp
  src/logic/review_gate.cpp
  src/logic/merge_risk.cpp
  src/logic/pr_disposition.cpp
  src/logic/complexity_comparison.cpp
  src/logic/risk_reassessment.cpp
  src/logic/local_contracts.cpp
  src/tools/eval.cpp)
target_include_directories(revisor_native_logic PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(revisor_native_logic PUBLIC revisor_native_common Lapilli::core)
revisor_configure_target(revisor_native_logic)

# The CLI (stage 2): config store, loopback API client, local PR commands.
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
add_library(revisor_native_cli STATIC
  src/cli/context.cpp
  src/cli/config_store.cpp
  src/cli/catalog.cpp
  src/cli/api_client.cpp
  src/cli/git.cpp
  src/cli/local_pr_commands.cpp
  src/cli/push_guard.cpp
  src/cli/push_guard_install.cpp
  src/cli/simple_commands.cpp
  src/cli/service_log.cpp
  src/cli/github_access.cpp
  src/cli/file_lock.cpp
  src/cli/push_command.cpp
  src/cli/service_link_config.cpp
  src/cli/service_versions.cpp
  src/cli/cloud_build.cpp
  src/cli/cloud_build_exchange.cpp
  src/cli/cloud_build_request.cpp
  src/cli/cloud_build_result.cpp
  src/cli/cloud_build_support.cpp)
target_link_libraries(revisor_native_cli PUBLIC revisor_native_logic Lapilli::net Lapilli::crypto OpenSSL::Crypto)
revisor_configure_target(revisor_native_cli)

add_executable(revisor src/cli/main.cpp)
target_link_libraries(revisor PRIVATE revisor_native_cli vendor_boost_regex)
revisor_configure_target(revisor)

# Stage 5a: the review worker's process boundary and Git workspace (process.mjs, workspace.mjs,
# review-diff.mjs, scratch-space.mjs, git-trust.mjs, worktree-mutation-lock.mjs); stage 5b: the
# registered-check sequence (ci.mjs, praesidium-ci.mjs, cpp-code-check-ci.mjs and what they call).
# plan_scheduler / plan_executor run an Augur execution plan (spec/feature/plan-execution.md); they have
# no Node counterpart and the review flow does not call them yet.
add_library(revisor_native_worker STATIC
  src/worker/process.cpp
  src/worker/workspace.cpp
  src/worker/review_checkout.cpp
  src/worker/registered_checks.cpp
  src/worker/check_options.cpp
  src/worker/test_units.cpp
  src/worker/db_credentials.cpp
  src/worker/node_tools.cpp
  src/worker/registered_tests.cpp
  src/worker/augur_checks.cpp
  src/worker/cpp_code_checks.cpp
  src/worker/anatomia_review.cpp
  src/worker/security_scan.cpp
  src/worker/codex_runtime.cpp
  src/worker/reviewer.cpp
  src/worker/review_prompt.cpp
  src/worker/review_basis.cpp
  src/worker/review_report.cpp
  src/worker/support.cpp
  src/worker/notices.cpp
  src/worker/loopback_http.cpp
  src/worker/review_strategy.cpp
  src/worker/review_stage_progress.cpp
  src/worker/test_autofix.cpp
  src/worker/plan_advisor.cpp
  src/worker/pr_narrative.cpp
  src/worker/elegantia_antipatterns.cpp
  src/worker/concordia_context.cpp
  src/worker/review_work.cpp
  src/worker/autofix_run.cpp src/worker/partial_verification.cpp src/worker/review_fallback.cpp
  src/worker/review_gate_result.cpp src/worker/review_runner.cpp src/worker/review_runner_support.cpp src/worker/review_steps.cpp
  src/worker/local_reporter.cpp src/worker/local_reporter_journal.cpp src/worker/pr_lifecycle_notice.cpp src/worker/reporter_values.cpp
  src/worker/retry_review.cpp src/worker/risk_notice.cpp src/worker/risk_reassessment.cpp
  src/worker/review_scheduler.cpp
  src/worker/stage_child.cpp
  src/worker/review_worker.cpp
  src/worker/merge_repository.cpp
  src/worker/plan_scheduler.cpp
  src/worker/speculation.cpp
  src/worker/speculative_contract.cpp
  src/worker/plan_executor.cpp)
target_link_libraries(revisor_native_worker PUBLIC revisor_native_cli Lapilli::one_shot PRIVATE vendor_boost_regex)
revisor_configure_target(revisor_native_worker)

# Stage 5e: the merge path (merge-repository.mjs is in the worker library; base-relanding.mjs,
# base-reconcile.mjs, checkout-sync.mjs, the publication records and what local-merge.mjs calls).
add_library(revisor_native_merge STATIC
  src/merge/publication_records.cpp
  src/merge/checkout_sync.cpp
  src/merge/base_relanding.cpp
  src/merge/github_port.cpp
  src/merge/base_reconcile.cpp
  src/merge/release_version.cpp
  src/merge/git_publication.cpp
  src/merge/release_publisher.cpp
  src/merge/local_merge.cpp
  src/merge/publish_pending.cpp
  src/merge/manual_release.cpp
  src/merge/release_service.cpp)
target_link_libraries(revisor_native_merge PUBLIC revisor_native_worker PRIVATE vendor_boost_regex)
revisor_configure_target(revisor_native_merge)

# Stage 4: the HTTP server (Boost.Beast, since Lapilli's server has no Upgrade), the routing of
# server.mjs / ui-server.mjs / server-cli-api.mjs / quiz-http.mjs and the /v1/pr-events WebSocket.
add_library(revisor_native_server STATIC
  src/server/http_server.cpp src/server/websocket_reader.cpp
  src/server/contracts.cpp
  src/server/cli_api.cpp src/server/json_values.cpp src/server/pull_request_list.cpp
  src/server/request_handler.cpp src/server/request_routes.cpp src/server/responses.cpp src/server/ui_api.cpp
  src/server/ui_pages.cpp)
target_link_libraries(revisor_native_server PUBLIC revisor_native_cli PRIVATE lapilli_boost vendor_boost_regex OpenSSL::Crypto)
if(WIN32)
  target_link_libraries(revisor_native_server PRIVATE ws2_32 mswsock)
endif()
revisor_configure_target(revisor_native_server)

# /health answers the package.json version when no service version is injected (own-version.mjs).
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../package.json")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../package.json" REVISOR_PACKAGE_JSON)
string(JSON REVISOR_PACKAGE_VERSION GET "${REVISOR_PACKAGE_JSON}" version)

# Stage 3: the state DB (SQLite) and the stores on it.
if(REVISOR_NATIVE_SQLITE)
  add_library(revisor_native_store STATIC
    src/store/db_port.cpp
    src/store/revisor_db.cpp
    src/store/blobs.cpp
    src/store/state_store.cpp
    src/store/job_store.cpp
    src/store/handoff_store.cpp
    src/store/event_feed.cpp
    src/store/exclusive_file.cpp
    src/store/retention.cpp
    src/store/log_file_${REVISOR_PLATFORM}.cpp)
  target_link_libraries(revisor_native_store PUBLIC revisor_native_cli vendor_sqlite PRIVATE vendor_zlib)
  revisor_configure_target(revisor_native_store)

  # Stage 4d: the server's services answered from the state DB.
  add_library(revisor_native_server_store STATIC src/server/store_services.cpp src/server/worker_event_relay.cpp)
  target_link_libraries(revisor_native_server_store PUBLIC revisor_native_server revisor_native_store)
  revisor_configure_target(revisor_native_server_store)

  # Stage 5d: waking the review worker (worker-spawn.mjs, persistent-queue.mjs, repository-access.mjs).
  add_library(revisor_native_worker_store STATIC src/worker/worker_spawn.cpp src/worker/concordia_notices.cpp
    src/worker/review_queue.cpp
    src/chain/review_journal.cpp
    src/worker/worker_spawn_${REVISOR_PLATFORM}.cpp)
  target_link_libraries(revisor_native_worker_store PUBLIC revisor_native_worker revisor_native_store)
  revisor_configure_target(revisor_native_worker_store)

  # The chains (AIFormat protocol/stateful-process-chain.md): the units of a review.
  add_library(revisor_native_chain STATIC src/chain/review_tree.cpp src/chain/chain_store.cpp src/chain/review_chains.cpp)
  target_link_libraries(revisor_native_chain PUBLIC revisor_native_worker_store portus::portus)
  revisor_configure_target(revisor_native_chain)

  # The link between services (Celeritas, spec/interface/service-link.md): who may connect, and the operations it serves.
  add_library(revisor_native_wire STATIC
    src/wire/basis_source.cpp
    src/wire/chain_ledger.cpp
    src/wire/contract.cpp
    src/wire/crew.cpp
    src/wire/failures.cpp
    src/wire/link_host.cpp
    src/wire/merge_chains.cpp
    src/wire/params.cpp
    src/wire/query_chains.cpp
    src/wire/reads.cpp
    src/wire/review_orders.cpp
    src/wire/service_link.cpp
    src/wire/state_feed.cpp
    src/wire/state_http.cpp
    src/wire/writes.cpp)
  target_link_libraries(revisor_native_wire PUBLIC revisor_native_server revisor_native_chain Celeritas::celeritas portus::portus)
  revisor_configure_target(revisor_native_wire)

  # Stage 5e: the write paths of LocalPrService (submit, re-review, close, merge, auto-merge).
  add_library(revisor_native_service STATIC src/service/local_pr_service.cpp src/service/local_pr_merge.cpp
    src/service/local_pr_review.cpp src/service/local_pr_values.cpp src/service/review_context.cpp src/service/review_lanes.cpp
    src/service/pull_request_diffs.cpp)
  target_link_libraries(revisor_native_service PUBLIC revisor_native_merge revisor_native_worker_store revisor_native_store)
  revisor_configure_target(revisor_native_service)
  # The service quiz (stage 6): its own SQLite file beside the state anchor.
  add_library(revisor_native_quiz STATIC src/quiz/quiz.cpp src/quiz/quiz_store.cpp src/quiz/quiz_service.cpp)
  target_link_libraries(revisor_native_quiz PUBLIC revisor_native_merge revisor_native_store)
  revisor_configure_target(revisor_native_quiz)
endif()

add_executable(revisor-native src/tools/revisor_native_main.cpp src/tools/serve_bridge.cpp src/tools/workspace_runner.cpp src/tools/merge_runner.cpp
  src/tools/checks_runner.cpp
  src/tools/review_tools_runner.cpp
  src/tools/review_flow_calls.cpp
  src/tools/reporter_calls.cpp
  src/tools/notice_calls.cpp
  src/tools/plan_runner.cpp src/tools/speculative_runner.cpp)
target_link_libraries(revisor-native PRIVATE revisor_native_logic revisor_native_server revisor_native_worker revisor_native_merge vendor_boost_regex)
if(REVISOR_NATIVE_SQLITE)
  target_sources(revisor-native PRIVATE src/tools/store_runner.cpp src/tools/services_runner.cpp src/tools/serve_runner.cpp src/tools/retention_tool.cpp src/tools/local_pr_runner.cpp
    src/tools/worker_command.cpp src/tools/review_queue_runner.cpp
    src/tools/shadow_command.cpp src/tools/quiz_runner.cpp)
  target_link_libraries(revisor-native PRIVATE revisor_native_store revisor_native_server_store revisor_native_worker_store revisor_native_service revisor_native_quiz
    revisor_native_chain revisor_native_wire)
  target_compile_definitions(revisor-native PRIVATE REVISOR_NATIVE_HAS_SQLITE=1)
  revisor_place_runtime_dlls(revisor-native)
endif()
target_compile_definitions(revisor-native PRIVATE REVISOR_NATIVE_VERSION="${PROJECT_VERSION}"
  REVISOR_PACKAGE_VERSION="${REVISOR_PACKAGE_VERSION}")
revisor_configure_target(revisor-native)

if(REVISOR_NATIVE_TESTS)
  enable_testing()
  # revisor_add_test(<module>/<unit> DOMAIN <domain> [LIBRARIES <target>...]): tests/<module>/test_<unit>.cpp
  # with the shared main, registered as revisor.native.<unit> under the label of its domain.
  function(revisor_add_test path)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "DOMAIN" "LIBRARIES")
    if(NOT arg_DOMAIN OR arg_UNPARSED_ARGUMENTS)
      message(FATAL_ERROR "revisor_add_test(${path}): DOMAIN <domain> [LIBRARIES <target>...]")
    endif()
    cmake_path(GET path PARENT_PATH module)
    cmake_path(GET path FILENAME name)
    add_executable(revisor_native_test_${name} tests/${module}/test_${name}.cpp)
    target_link_libraries(revisor_native_test_${name} PRIVATE Lapilli::test_main revisor_native_logic ${arg_LIBRARIES})
    revisor_configure_target(revisor_native_test_${name})
    add_test(NAME revisor.native.${name} COMMAND revisor_native_test_${name})
    set_tests_properties(revisor.native.${name} PROPERTIES LABELS ${arg_DOMAIN} TIMEOUT 120)
  endfunction()
  revisor_add_test(common/js_regex DOMAIN node-semantics)
  revisor_add_test(logic/leakage DOMAIN review-gate)
  revisor_add_test(logic/change_classification DOMAIN review-gate)
  revisor_add_test(logic/host_policy DOMAIN ui-http-boundary)
  revisor_add_test(common/js_string DOMAIN node-semantics)
  revisor_add_test(common/js_date DOMAIN node-semantics)
  revisor_add_test(common/node_process DOMAIN node-semantics)
  revisor_add_test(logic/confidential_terms DOMAIN review-gate)
  revisor_add_test(logic/decision DOMAIN review-gate)
  revisor_add_test(worker/review_basis DOMAIN review-gate LIBRARIES revisor_native_worker)
  revisor_add_test(server/ui_pages DOMAIN review-ui LIBRARIES revisor_native_server)
  revisor_add_test(server/websocket_reader DOMAIN ui-http-boundary LIBRARIES revisor_native_server)
  revisor_add_test(worker/review_scheduler DOMAIN review-queue-scheduling LIBRARIES revisor_native_worker)
  set_tests_properties(revisor.native.review_scheduler PROPERTIES ENVIRONMENT "REVISOR_NATIVE_BIN=$<TARGET_FILE:revisor-native>")
  revisor_add_test(worker/review_runner DOMAIN review-plan LIBRARIES revisor_native_worker)
  revisor_add_test(worker/test_units DOMAIN review-gate LIBRARIES revisor_native_worker)
  revisor_add_test(worker/plan_scheduler DOMAIN runtime-execution LIBRARIES revisor_native_worker)
  revisor_add_test(worker/plan_executor DOMAIN runtime-execution LIBRARIES revisor_native_worker)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
      add_test(NAME revisor.native.speculation COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/worker/test_speculation.py" $<TARGET_FILE:revisor-native>)
      set_tests_properties(revisor.native.speculation PROPERTIES LABELS runtime-execution TIMEOUT 120)
    endif()
  endif()
  add_test(NAME revisor.native.version COMMAND revisor-native version)
  if(REVISOR_NATIVE_SQLITE)
    revisor_add_test(common/failure_code DOMAIN remote-publication LIBRARIES revisor_native_merge)
    revisor_add_test(quiz/quiz_service DOMAIN service-quiz LIBRARIES revisor_native_quiz)
    revisor_add_test(worker/review_queue DOMAIN review-queue-scheduling LIBRARIES revisor_native_worker_store)
    revisor_add_test(worker/worker_spawn DOMAIN review-queue-scheduling LIBRARIES revisor_native_worker_store)
    revisor_add_test(store/db_port DOMAIN persistent-review-state LIBRARIES revisor_native_store)
    revisor_add_test(store/exclusive_file DOMAIN persistent-review-state LIBRARIES revisor_native_store)
    revisor_add_test(worker/concordia_notices DOMAIN pr-notification LIBRARIES revisor_native_worker_store)
    revisor_add_test(server/worker_event_relay DOMAIN ui-http-boundary LIBRARIES revisor_native_server_store)
    revisor_add_test(chain/review_chain DOMAIN review-chain LIBRARIES revisor_native_chain)
    revisor_add_test(chain/review_chains DOMAIN review-chain LIBRARIES revisor_native_chain)
    revisor_add_test(wire/service_link DOMAIN service-link LIBRARIES revisor_native_wire)
    # The other services beside `serve`, for tests/serve/service-link.mjs.
    add_executable(revisor_native_link_peer tests/wire/link_peer.cpp)
    target_link_libraries(revisor_native_link_peer PRIVATE Celeritas::celeritas portus::portus OpenSSL::Crypto)
    revisor_configure_target(revisor_native_link_peer)
    add_dependencies(revisor_native_link_peer revisor-native)
    add_dependencies(revisor_native_test_service_link revisor-native) # which puts the DLL into the same directory
    revisor_add_test(wire/link_host DOMAIN service-link LIBRARIES revisor_native_wire)
    revisor_add_test(wire/merge_chains DOMAIN service-link LIBRARIES revisor_native_wire)
    revisor_add_test(wire/review_orders DOMAIN service-link LIBRARIES revisor_native_wire)
    revisor_add_test(wire/state_feed DOMAIN service-link LIBRARIES revisor_native_wire)
    revisor_add_test(wire/org_separation DOMAIN service-link LIBRARIES revisor_native_wire)
    revisor_add_test(wire/state_http DOMAIN service-link LIBRARIES revisor_native_wire)
    add_dependencies(revisor_native_test_review_orders revisor-native)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
      add_test(NAME revisor.native.sfpc_v4
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/wire/sfpc_v4.py" "$<TARGET_FILE_DIR:revisor-native>")
      set_tests_properties(revisor.native.sfpc_v4 PROPERTIES LABELS service-link TIMEOUT 150)
    endif()
    revisor_add_test(merge/merge_progress DOMAIN remote-publication LIBRARIES revisor_native_merge)
    revisor_add_test(merge/repository_changes DOMAIN remote-publication LIBRARIES revisor_native_merge)
    if(WIN32)
      # The server's Git on Windows is its own copy; the tests take the one of this machine.
      find_package(Git REQUIRED)
      cmake_path(GET GIT_EXECUTABLE PARENT_PATH git_root)
      while(NOT EXISTS "${git_root}/cmd/git.exe")
        cmake_path(GET git_root PARENT_PATH git_parent)
        if(git_parent STREQUAL git_root)
          message(FATAL_ERROR "no cmd/git.exe above ${GIT_EXECUTABLE}")
        endif()
        set(git_root "${git_parent}")
      endwhile()
      set_tests_properties(revisor.native.merge_progress revisor.native.repository_changes PROPERTIES ENVIRONMENT "REVISOR_GIT_ROOT=${git_root}")
    endif()
    add_dependencies(revisor_native_test_merge_chains revisor-native)
    add_dependencies(revisor_native_test_link_host revisor-native)
    revisor_add_test(wire/service_link_config DOMAIN service-link LIBRARIES revisor_native_cli OpenSSL::Crypto)
    set_tests_properties(revisor.native.worker_spawn PROPERTIES ENVIRONMENT "REVISOR_NATIVE_BIN=$<TARGET_FILE:revisor-native>")
  endif()
  if(REVISOR_NATIVE_SQLITE AND REVISOR_NATIVE_SYSTEM_SQLITE)
    set_tests_properties(revisor.native.version PROPERTIES PASS_REGULAR_EXPRESSION "\"sqlite\":\"3\\.")
  elseif(REVISOR_NATIVE_SQLITE)
    set_tests_properties(revisor.native.version PROPERTIES PASS_REGULAR_EXPRESSION "\"sqlite\":\"3\\.47\\.2\"")
  else()
    set_tests_properties(revisor.native.version PROPERTIES PASS_REGULAR_EXPRESSION "\"boost\":\"1\\.87\\.0\"")
  endif()
endif()

# Fuzz entries: the corpus runs under ctest, and the libFuzzer executables with REVISOR_NATIVE_FUZZ.
add_subdirectory(fuzz)

ludiars_cxx_check_targets(PREFIX revisor MODE FATAL_ERROR)
