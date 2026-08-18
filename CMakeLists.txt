cmake_minimum_required(VERSION 3.20)
project(lobengine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if (NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Warnings-as-policy: every non-negotiable from the project conventions doc.
# MSVC uses /W4 instead of -Wall -Wextra; MinGW/Clang use the GCC-style flags.
if (MSVC)
  add_compile_options(/W4)
else()
  add_compile_options(-Wall -Wextra)
endif()

option(LOB_WERROR "Treat warnings as errors" OFF)
if (LOB_WERROR AND NOT MSVC)
  add_compile_options(-Werror)
endif()

option(LOB_SANITIZE "Build with ASan+UBSan" OFF)
if (LOB_SANITIZE AND NOT MSVC)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()

add_library(lob_headers INTERFACE)
target_include_directories(lob_headers INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(lob_headers INTERFACE cxx_std_20)

# ---- Catch2 (vendored, amalgamated single header/source — see third_party/) ----
add_library(catch2_amalgamated STATIC third_party/catch2/catch_amalgamated.cpp)
target_include_directories(catch2_amalgamated PUBLIC third_party)
target_compile_features(catch2_amalgamated PUBLIC cxx_std_17)

enable_testing()

# MinGW builds dynamically link the GCC/pthread runtime. Windows resolves
# DLLs from the exe's own directory before PATH, so copy the runtime DLLs
# next to every built executable — otherwise the binary fails at process
# start with STATUS_DLL_NOT_FOUND even though the DLLs exist somewhere on
# PATH, depending on how the process was launched.
function(lob_copy_runtime_dlls target)
  if (MINGW)
    get_filename_component(LOB_MINGW_BIN ${CMAKE_CXX_COMPILER} DIRECTORY)
    foreach(dll libgcc_s_seh-1.dll libwinpthread-1.dll libstdc++-6.dll)
      if (EXISTS "${LOB_MINGW_BIN}/${dll}")
        add_custom_command(TARGET ${target} POST_BUILD
          COMMAND ${CMAKE_COMMAND} -E copy_if_different "${LOB_MINGW_BIN}/${dll}" "$<TARGET_FILE_DIR:${target}>")
      endif()
    endforeach()
  endif()
endfunction()

add_executable(lob_tests
  tests/unit/test_naive_book.cpp
  tests/unit/test_fast_book.cpp
  tests/unit/test_pool.cpp
  tests/unit/test_hashmap.cpp
)
target_link_libraries(lob_tests PRIVATE lob_headers catch2_amalgamated)
add_test(NAME lob_tests COMMAND lob_tests)
lob_copy_runtime_dlls(lob_tests)

add_executable(lob_differential_fuzz
  tests/property/test_differential.cpp
)
target_link_libraries(lob_differential_fuzz PRIVATE lob_headers)
lob_copy_runtime_dlls(lob_differential_fuzz)

add_executable(lob_bench_ops
  benchmarks/bench_ops.cpp
)
target_link_libraries(lob_bench_ops PRIVATE lob_headers)
if (NOT MSVC)
  target_compile_options(lob_bench_ops PRIVATE -O3)
endif()
lob_copy_runtime_dlls(lob_bench_ops)

add_executable(lob_replay_synthetic
  scripts/replay_synthetic.cpp
)
target_link_libraries(lob_replay_synthetic PRIVATE lob_headers)
if (NOT MSVC)
  target_compile_options(lob_replay_synthetic PRIVATE -O3)
endif()
lob_copy_runtime_dlls(lob_replay_synthetic)
