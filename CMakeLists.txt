# Jolt, built with CMake: the jolt client and the unit test program, as
# jolt.build and build.jolt describe them. It is an additional way to build
# Jolt, for those who have neither Jolt (ADR-0026): the legacy build stays
# the reference for the quality gates, which CMake is no part of, and this
# build doesn't run the ADR-0021 check or the tutorial's.
#
#   git submodule update --init
#   nix-shell --run 'cmake -S . -B build/cmake -G Ninja'
#   nix-shell --run 'cmake --build build/cmake'
#   nix-shell --run 'ctest --test-dir build/cmake --output-on-failure'
#
# The programs are build/cmake/jolt and build/cmake/jolt.tests. Jolt is
# C++26 with static reflection, which needs GCC 16 (ADR-0001); the Nix shell
# of shell.nix has it, for musl, with the libraries below as static
# libraries, protoc, cmake and ninja (ADR-0015, ADR-0016). go++ is built
# from the submodule third_party/go++ by its own CMakeLists.txt; the
# libraries of the machine (OpenSSL, zlib, liburing, libzstd, liblz4,
# liblzma, libbz2, mimalloc and googletest) are found, never built
# (third_party/go++/cmake/GoppSystemLibrary.cmake).
#
# Without a CMAKE_BUILD_TYPE, the sources are compiled as jolt.build
# compiles them: -O2, line tables only (-g1) and NDEBUG; with one, with
# CMake's flags for it instead.
#
# Options:
#   JOLT_BUILD_TESTS  build jolt.tests and register it with CTest (on by
#                     default)
#   JOLT_TEST_FILTER  the googletest filter of the CTest test ("*"), as
#                     jolt.verify's parameter filter
#   JOLT_MIMALLOC     link mimalloc in place of the C library's malloc
#                     (ADR-0016; on by default on Linux only)
#   JOLT_PROTOC_GEN_GOPP  a protoc-gen-gopp that runs on this machine, for a
#                     cross build; by default the one this build makes
#   GOPP_STATIC       go++'s option, which Jolt's programs follow: link fully
#                     statically (-static). On by default when the compiler
#                     targets musl (ADR-0016) or is MinGW's.
cmake_minimum_required(VERSION 3.25)
project(jolt LANGUAGES C CXX ASM)

set(jolt_mimalloc_default ON)
if(WIN32)
  # The UCRT's malloc: mimalloc replaces musl's, which Windows doesn't have.
  set(jolt_mimalloc_default OFF)
elseif(APPLE)
  # macOS' malloc, for the same reason (docs/macos-port.md).
  set(jolt_mimalloc_default OFF)
endif()
option(JOLT_BUILD_TESTS "Build Jolt's test program jolt.tests and register it with CTest" ON)
set(JOLT_TEST_FILTER "*" CACHE STRING "The googletest filter of the CTest test jolt.tests")
option(JOLT_MIMALLOC "Link mimalloc in place of the C library's malloc (ADR-0016)" ${jolt_mimalloc_default})
set(JOLT_PROTOC_GEN_GOPP "" CACHE FILEPATH
  "A protoc-gen-gopp that runs on this machine (for a cross build); empty: the one this build makes")

# ---------------------------------------------------------------------------
# go++, from the submodule: only what Jolt links is built.

if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/go++/CMakeLists.txt")
  message(FATAL_ERROR
    "third_party/go++ is empty or has no CMakeLists.txt: run "
    "git submodule update --init")
endif()
add_subdirectory(third_party/go++ EXCLUDE_FROM_ALL)
include(third_party/go++/cmake/GoppSystemLibrary.cmake)
include(third_party/go++/cmake/GoppAddTest.cmake)

set(jolt_gopp_libraries
  gopp::gopp gopp::cmd gopp::sys gopp::term gopp::zstd gopp::lz4 gopp::xz
  gopp::bzip2 gopp::yaml gopp::fsnotify gopp::protobuf gopp::grpc)
if(NOT WIN32)
  # go++ has x/pty for Linux and macOS.
  list(APPEND jolt_gopp_libraries gopp::pty)
endif()
foreach(library IN LISTS jolt_gopp_libraries)
  if(NOT TARGET ${library})
    message(FATAL_ERROR
      "Jolt needs go++'s ${library}, which go++ doesn't build here: the "
      "library it is a binding of (libzstd, liblz4, liblzma or libbz2) "
      "wasn't found on the machine.")
  endif()
endforeach()

# ---------------------------------------------------------------------------
# The settings of Jolt's own code (preset jolt.cxx of jolt.build): C++26
# with static reflection, warnings as errors (turn that off with
# --compile-no-warning-as-error), frame pointers. A release build with line
# tables only (CXX-018), unless a build type chooses its own flags.

set(jolt_default_options "")
set(jolt_default_definitions "")
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(jolt_default_options -O2 -g1)
  set(jolt_default_definitions NDEBUG)
endif()

function(jolt_compile_settings target)
  target_compile_features(${target} PUBLIC cxx_std_26)
  set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF COMPILE_WARNING_AS_ERROR ON)
  target_compile_options(${target} PRIVATE
    -freflection -Wall -Wextra -pedantic -Wno-unused-parameter
    -fno-omit-frame-pointer ${jolt_default_options})
  target_compile_definitions(${target} PRIVATE ${jolt_default_definitions})
endfunction()

# One of Jolt's programs (preset jolt.program): linked fully statically
# where the C library supports it (ADR-0016), with mimalloc. -lmimalloc
# comes after the archives that call malloc and before the C library, so
# that mimalloc defines malloc, free and the rest.
function(jolt_program target)
  jolt_compile_settings(${target})
  if(GOPP_STATIC)
    target_link_options(${target} PRIVATE -static)
  else()
    target_link_options(${target} PRIVATE -static-libstdc++ -static-libgcc)
  endif()
  target_link_libraries(${target} PRIVATE jolt_lib)
  if(JOLT_MIMALLOC)
    target_link_libraries(${target} PRIVATE jolt_sys_mimalloc)
  endif()
endfunction()

if(JOLT_MIMALLOC)
  gopp_system_library(jolt_sys_mimalloc REQUIRED
    PKG_CONFIG mimalloc
    LIBS mimalloc HEADER mimalloc.h)
endif()

# ---------------------------------------------------------------------------
# The official BLAKE3 C implementation, vendored unmodified (ADR-0009), with
# its x86-64 assembly for the target's calling convention: System V's, or
# Win64's in the GNU assembler's syntax; or its NEON code for arm64. Built without Jolt's warnings as
# errors, since it isn't Jolt's code.

if(WIN32)
  file(GLOB blake3_assembly CONFIGURE_DEPENDS third_party/blake3/*_x86-64_windows_gnu.S)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
  set(blake3_assembly third_party/blake3/blake3_neon.c)
else()
  file(GLOB blake3_assembly CONFIGURE_DEPENDS third_party/blake3/*_x86-64_unix.S)
endif()
add_library(blake3 STATIC
  third_party/blake3/blake3.c
  third_party/blake3/blake3_dispatch.c
  third_party/blake3/blake3_portable.c
  ${blake3_assembly})
target_include_directories(blake3 PUBLIC third_party/blake3)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  target_compile_options(blake3 PRIVATE -O2)
endif()

# ---------------------------------------------------------------------------
# The messages and services of contracts/scheduler.proto and
# contracts/cache.proto (ADR-0010), generated at build time with the
# machine's protoc (3.15 or later) and go++'s protoc-gen-gopp; the generated
# code isn't checked in. For foo.proto the plugin writes foo.pb.cpp and
# foo.pb.hpp, and foo_grpc.pb.cpp and foo_grpc.pb.hpp for its services.

find_program(JOLT_PROTOC protoc REQUIRED
  DOC "protoc, which generates the C++ of the contracts' .proto files")
if(JOLT_PROTOC_GEN_GOPP)
  set(jolt_protoc_gen_gopp "${JOLT_PROTOC_GEN_GOPP}")
  set(jolt_protoc_gen_gopp_depends "${JOLT_PROTOC_GEN_GOPP}")
else()
  set(jolt_protoc_gen_gopp "$<TARGET_FILE:protoc-gen-gopp>")
  set(jolt_protoc_gen_gopp_depends protoc-gen-gopp)
endif()

set(jolt_proto_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
set(jolt_proto_sources "")
foreach(proto scheduler cache)
  set(outputs
    "${jolt_proto_dir}/${proto}.pb.cpp" "${jolt_proto_dir}/${proto}.pb.hpp"
    "${jolt_proto_dir}/${proto}_grpc.pb.cpp" "${jolt_proto_dir}/${proto}_grpc.pb.hpp")
  add_custom_command(
    OUTPUT ${outputs}
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${jolt_proto_dir}"
    COMMAND "${JOLT_PROTOC}"
      "--plugin=protoc-gen-gopp=${jolt_protoc_gen_gopp}"
      "--gopp_out=grpc:${jolt_proto_dir}"
      -I "${CMAKE_CURRENT_SOURCE_DIR}/requirements/contracts"
      "${CMAKE_CURRENT_SOURCE_DIR}/requirements/contracts/${proto}.proto"
    DEPENDS "requirements/contracts/${proto}.proto" ${jolt_protoc_gen_gopp_depends}
    COMMENT "Generating ${proto}.pb.cpp and ${proto}_grpc.pb.cpp"
    VERBATIM)
  list(APPEND jolt_proto_sources ${outputs})
endforeach()

add_library(jolt_proto STATIC ${jolt_proto_sources})
jolt_compile_settings(jolt_proto)
target_include_directories(jolt_proto PUBLIC "${jolt_proto_dir}")
target_link_libraries(jolt_proto PUBLIC gopp::gopp gopp::protobuf gopp::grpc)

# ---------------------------------------------------------------------------
# Everything of Jolt but main(), shared by the client and the tests:
# libjolt.a. A new source file in src/<area>/ needs no change here.
#
# On Windows (docs/windows-port.md) and macOS (docs/macos-port.md) without
# Linux's sources: the sandbox's
# (linux.cpp, seccomp.cpp, record.cpp) and the files named *_linux.cpp,
# whose counterparts are named *_windows.cpp, which Linux's builds compile
# to nothing. src/builtin/builtin.cpp embeds the builtin rules with #embed.

file(GLOB jolt_sources CONFIGURE_DEPENDS src/*/*.cpp)
if(WIN32 OR APPLE)
  list(FILTER jolt_sources EXCLUDE REGEX "(/(linux|seccomp|record)|_linux)\\.cpp$")
endif()
if(APPLE)
  # The shared cache's store is portable to macOS. The tests of the client
  # and the worker run it there; jolt cache serve refuses to.
  list(APPEND jolt_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/cache/shared_store_linux.cpp")
endif()
add_library(jolt_lib STATIC ${jolt_sources})
set_target_properties(jolt_lib PROPERTIES OUTPUT_NAME jolt)
jolt_compile_settings(jolt_lib)
target_include_directories(jolt_lib PUBLIC src)
target_link_libraries(jolt_lib PUBLIC ${jolt_gopp_libraries} blake3 jolt_proto)
if(APPLE)
  # libstdc++'s std::format converts a locale's text with iconv, which isn't
  # in macOS' libSystem.
  target_link_libraries(jolt_lib PUBLIC iconv)
endif()

# ---------------------------------------------------------------------------
# The jolt client.

file(GLOB jolt_cli_sources CONFIGURE_DEPENDS cmd/jolt/*.cpp)
add_executable(jolt ${jolt_cli_sources})
jolt_program(jolt)
install(TARGETS jolt RUNTIME)

# ---------------------------------------------------------------------------
# The unit test program, with its own main (tests/main.cpp). Its tests
# embed files of requirements/contracts, deploy/, rules/ and scripts/ with
# #embed. CTest runs it whole, which takes most of an hour; run a subset
# with jolt.tests --gtest_filter='DSL001*', or configure with
# -DJOLT_TEST_FILTER='DSL001*'. The tests use the host programs and the
# variables of the Nix shell (AGENTS.md), and skip without them.

if(JOLT_BUILD_TESTS)
  enable_testing()
  gopp_system_library(jolt_sys_googletest REQUIRED
    PACKAGE GTest TARGETS GTest::gtest
    PKG_CONFIG gtest
    LIBS gtest HEADER gtest/gtest.h)

  file(GLOB jolt_test_sources CONFIGURE_DEPENDS tests/*/*.cpp)
  if(WIN32 OR APPLE)
    # Without the tests of what is Linux's alone: the seccomp filter, the
    # index's benchmark and Nix (DIST-005).
    list(FILTER jolt_test_sources EXCLUDE REGEX
      "/(abi32_test|index_bench_test|nix_test|nix_shell_test)\\.cpp$")
  endif()
  if(WIN32)
    # Nor those of the shared cache's server and store and the scheduler,
    # which run only on Linux, and in the tests on macOS.
    list(FILTER jolt_test_sources EXCLUDE REGEX "/shared_store_test\\.cpp$")
    foreach(source IN LISTS jolt_test_sources)
      if(source MATCHES "/server_test\\.cpp$" AND NOT source MATCHES "/lsp/server_test\\.cpp$")
        list(REMOVE_ITEM jolt_test_sources "${source}")
      endif()
    endforeach()
  endif()

  add_executable(jolt.tests tests/main.cpp ${jolt_test_sources})
  jolt_program(jolt.tests)
  target_include_directories(jolt.tests PRIVATE tests)
  target_link_libraries(jolt.tests PRIVATE jolt_sys_googletest)
  if(WIN32)
    # Linux's 8 MiB main-thread stack, where the tests run (MinGW's is
    # 2 MiB).
    target_link_options(jolt.tests PRIVATE "-Wl,--stack,8388608")
  endif()

  gopp_add_test(jolt.tests jolt.tests --gtest_brief=1 "--gtest_filter=${JOLT_TEST_FILTER}")
endif()
