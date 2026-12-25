# Fuzz entries for what Revisor reads from outside (spec/feature/native-fuzz.md).
#   REVISOR_NATIVE_TESTS: fuzz_corpus_<target> runs <module>/corpus/<target>/ once per file under ctest,
#                         with every compiler.
#   REVISOR_NATIVE_FUZZ:  revisor_native_fuzz_<target> is the libFuzzer executable (Clang; every target of
#                         the build then has ASan + UBSan and coverage).
#                         Run: revisor_native_fuzz_<target> -max_total_time=60 <new inputs> <corpus>
function(revisor_add_fuzz module target)
  set(source "${module}/fuzz_${target}.cpp")
  set(corpus "${CMAKE_CURRENT_SOURCE_DIR}/${module}/corpus/${target}")
  if(REVISOR_NATIVE_TESTS)
    add_executable(revisor_native_fuzz_corpus_${target} ${source} corpus_main.cpp)
    target_link_libraries(revisor_native_fuzz_corpus_${target} PRIVATE ${ARGN})
    target_include_directories(revisor_native_fuzz_corpus_${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    revisor_configure_target(revisor_native_fuzz_corpus_${target})
    add_test(NAME fuzz_corpus_${target} COMMAND revisor_native_fuzz_corpus_${target} "${corpus}")
    set_tests_properties(fuzz_corpus_${target} PROPERTIES LABELS sanitize TIMEOUT 120)
  endif()
  if(REVISOR_NATIVE_FUZZ)
    add_executable(revisor_native_fuzz_${target} ${source})
    target_link_libraries(revisor_native_fuzz_${target} PRIVATE ${ARGN})
    target_include_directories(revisor_native_fuzz_${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(revisor_native_fuzz_${target} PRIVATE -fsanitize=fuzzer)
    target_link_options(revisor_native_fuzz_${target} PRIVATE -fsanitize=fuzzer)
    revisor_configure_target(revisor_native_fuzz_${target})
  endif()
endfunction()

revisor_add_fuzz(common js_json revisor_native_common)
revisor_add_fuzz(common js_text revisor_native_common)
revisor_add_fuzz(logic diff_text revisor_native_logic)
revisor_add_fuzz(logic host_policy revisor_native_logic)
revisor_add_fuzz(cli remote_url revisor_native_cli)
revisor_add_fuzz(server api_contracts revisor_native_server)
revisor_add_fuzz(server request_handler revisor_native_server)
revisor_add_fuzz(worker model_reply revisor_native_worker)
if(REVISOR_NATIVE_SQLITE)
  revisor_add_fuzz(store blob_codec revisor_native_store)
  revisor_add_fuzz(quiz quiz_reply revisor_native_quiz)
endif()
