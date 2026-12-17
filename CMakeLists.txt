cmake_minimum_required(VERSION 3.20)

project(
  slang-netlist
  VERSION 0.14.0
  LANGUAGES CXX)

include(FetchContent)

option(BUILD_DOCS "Include documentation in the build" ON)
option(ENABLE_EXTERNAL_TESTS "Include tests using code from external sources"
       OFF)
option(ENABLE_PY_BINDINGS "Enable Python bindings" OFF)
option(CODE_COVERAGE "Enable code coverage" OFF)

# Required for slang to link with pyslang_netlist.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(cmake/CPM.cmake)

if(USE_SANITIZER OR USE_STATIC_ANALYZER)
  cpmaddpackage(
    "gh:StableCoder/cmake-scripts#c012a75c255e57523c9e2faacd86356439318542")
endif()

include(cmake/sanitizers.cmake)

cpmaddpackage("gh:fmtlib/fmt#12.1.0")
cpmaddpackage("gh:catchorg/Catch2@3.14.0")
cpmaddpackage("gh:nlohmann/json@3.12.0")

# Split-mode nanobind extensions use the stable ABI, which on Windows needs the
# Python::SABIModule target.
if(ENABLE_PY_BINDINGS AND WIN32)
  find_package(Python REQUIRED COMPONENTS Interpreter Development.Module
                                          Development.SABIModule)
elseif(ENABLE_PY_BINDINGS)
  find_package(Python REQUIRED COMPONENTS Interpreter Development.Module)
else()
  find_package(Python REQUIRED COMPONENTS Interpreter)
endif()

# mimalloc replaces the global allocator, which the sanitizer runtimes also
# intercept.
if(USE_SANITIZER)
  set(SLANG_USE_MIMALLOC OFF)
endif()

# Build slang with pyslang enabled. Must match the pyslang release that
# pyproject.toml depends on.
cpmaddpackage(
  NAME
  slang
  GITHUB_REPOSITORY
  MikePopoloski/slang
  GIT_TAG
  v12.2
  OPTIONS
  "SLANG_INCLUDE_PYLIB ${ENABLE_PY_BINDINGS}"
  EXCLUDE_FROM_ALL
  OFF)

# Search path used by tests and examples to import the compiled extensions.
# nanobind's split mode keeps its runtime in the separate nanobind_backend
# package, which slang fetches into its build tree unless the Python environment
# already provides it.
set(PY_BINDINGS_PATH
    "${CMAKE_BINARY_DIR}/bindings/python:$<TARGET_FILE_DIR:pyslang>:${slang_BINARY_DIR}/bindings/nanobind_backend"
)

if(BUILD_DOCS)
  cpmaddpackage("gh:jothepro/doxygen-awesome-css@2.4.2")
  add_subdirectory(docs)
endif()

include(cmake/tools.cmake)

if(CODE_COVERAGE)

  if(NOT "${CMAKE_CXX_COMPILER_ID}" MATCHES "(Apple)?[Cc]lang")
    message(FATAL_ERROR "Coverage requires clang++ compiler")
  endif()

  # Find LLVM tools and LCOV
  find_program(LLVM_PROFDATA_PATH llvm-profdata)
  find_program(LLVM_COV_PATH llvm-cov)

  if(NOT LLVM_PROFDATA_PATH OR NOT LLVM_COV_PATH)
    message(FATAL_ERROR "Could not find llvm-profdata or llvm-cov")
  endif()

endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Version header for the tools, tagged with the git revision when available.
set(SLANG_NETLIST_VERSION_STRING "${PROJECT_VERSION}")
find_package(Git QUIET)
if(GIT_FOUND)
  execute_process(
    COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    OUTPUT_VARIABLE SLANG_NETLIST_GIT_HASH
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(SLANG_NETLIST_GIT_HASH)
    string(APPEND SLANG_NETLIST_VERSION_STRING "+${SLANG_NETLIST_GIT_HASH}")
  endif()
endif()
configure_file(cmake/Version.hpp.in
               ${PROJECT_BINARY_DIR}/include/common/Version.hpp)

add_subdirectory(source)
add_subdirectory(bindings)
add_subdirectory(tools)
enable_testing()
add_subdirectory(tests)

if(ENABLE_PY_BINDINGS)
  add_subdirectory(examples)
endif()

# Packaging

set(CPACK_PACKAGE_NAME "slang-netlist")
set(CPACK_PACKAGE_VERSION "${CMAKE_PROJECT_VERSION}")
set(CPACK_GENERATOR "ZIP;TGZ")
set(CPACK_VERBATIM_VARIABLES YES)
set(CPACK_PACKAGE_FILENAME "${CPACK_PACKAGE_NAME}-${CMAKE_PROJECT_VERSION}")
include(CPack)
