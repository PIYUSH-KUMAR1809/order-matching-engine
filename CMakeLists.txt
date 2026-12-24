cmake_minimum_required(VERSION 3.14)
project(OrderMatchingEngine VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(ENABLE_TSAN "Enable Thread Sanitizer" OFF)
option(ENABLE_CLANG_TIDY "Enable clang-tidy static analysis" OFF)
option(ENABLE_PGO_GEN "Build with Profile-Guided Optimization instrumentation" OFF)
option(ENABLE_NUMA "Enable libnuma NUMA-local allocation on Linux" ON)
option(PORTABLE_BUILD "Disable -march=native for distributable builds" OFF)
set(PGO_PROFILE_FILE "" CACHE FILEPATH "Path to PGO profile data file")

if(ENABLE_CLANG_TIDY)
  find_program(CLANG_TIDY_EXE NAMES "clang-tidy")
  if(CLANG_TIDY_EXE)
    message(STATUS "clang-tidy found: ${CLANG_TIDY_EXE}")
    set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
  else()
    message(WARNING "clang-tidy not found!")
  endif()
endif()

if(ENABLE_TSAN)
  add_compile_options(-fsanitize=thread)
  add_link_options(-fsanitize=thread)
elseif(NOT PORTABLE_BUILD)
  add_compile_options(-march=native)
endif()

if(ENABLE_PGO_GEN)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options(-fprofile-instr-generate)
    add_link_options(-fprofile-instr-generate)
  else()
    add_compile_options(-fprofile-generate)
    add_link_options(-fprofile-generate)
  endif()
elseif(PGO_PROFILE_FILE)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options("-fprofile-instr-use=${PGO_PROFILE_FILE}" -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date)
    add_link_options("-fprofile-instr-use=${PGO_PROFILE_FILE}")
  else()
    add_compile_options("-fprofile-use=${PGO_PROFILE_FILE}" -fprofile-correction)
    add_link_options("-fprofile-use=${PGO_PROFILE_FILE}")
  endif()
endif()

include(FetchContent)

FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip
)

set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

add_subdirectory(src)

enable_testing()
add_subdirectory(tests)
