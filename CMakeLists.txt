cmake_minimum_required(VERSION 3.25)

project(cuttlefish_virtuallte LANGUAGES C CXX)

# Cuttlefish builds its host tools as C++20 (build_variables.bzl).
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(BUILD_SHARED_LIBS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
# Same optimisation level as the Bazel "opt" mode used for the upstream
# Debian packages.
set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG")

# Debug information as in the upstream Debian packages (base/debian/rules):
# DWARF 4, which debhelper's debug-symbol handling expects. Source and build
# directories are mapped to relative names, so the binary does not depend on
# where the tree is checked out. This also covers Abseil, extracted in the
# build directory.
add_compile_options(-gdwarf-4
  -ffile-prefix-map=${CMAKE_SOURCE_DIR}=.
  -ffile-prefix-map=${CMAKE_BINARY_DIR}=build)

# --- Abseil: pinned release, built from the tarball in the repository and
# linked statically. The hash is also recorded in UPSTREAM.md.
include(FetchContent)
set(ABSL_PROPAGATE_CXX_STD ON)
set(ABSL_BUILD_TESTING OFF)
set(ABSL_ENABLE_INSTALL OFF)
set(ABSL_USE_EXTERNAL_GOOGLETEST OFF)
FetchContent_Declare(absl
  URL ${CMAKE_CURRENT_SOURCE_DIR}/third_party/abseil-cpp/abseil-cpp-20260107.0.tar.gz
  URL_HASH SHA256=4c124408da902be896a2f368042729655709db5e3004ec99f57e3e14439bc1b2
  DOWNLOAD_EXTRACT_TIMESTAMP ON)
FetchContent_MakeAvailable(absl)

# --- System libraries (Debian packages).
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(MBIM REQUIRED IMPORTED_TARGET mbim-glib)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
pkg_check_modules(JSONCPP REQUIRED IMPORTED_TARGET jsoncpp)
pkg_check_modules(GFLAGS REQUIRED IMPORTED_TARGET gflags)
pkg_check_modules(FMT REQUIRED IMPORTED_TARGET fmt)
pkg_check_modules(TINYXML2 REQUIRED IMPORTED_TARGET tinyxml2)
find_path(TL_EXPECTED_INCLUDE_DIR tl/expected.hpp REQUIRED)

# --- Compile options of the Cuttlefish cf_cc_* rules (build_variables.bzl).
add_library(cfvl_copts INTERFACE)
target_compile_options(cfvl_copts INTERFACE -ftrivial-auto-var-init=zero)
target_compile_definitions(cfvl_copts INTERFACE NODISCARD_EXPECTED)

# Warning options, set in one call per target so that each -Wno-* comes after
# -Wall (CMake keeps the order within a target but puts a target's own options
# before those it inherits).
#
# cfvl_warnings_vendored(<target> [-Wno-...]): Cuttlefish library code. -Wall
# plus the -Wno-* of its upstream BUILD.bazel, without -Werror, as upstream.
function(cfvl_warnings_vendored target)
  target_compile_options(${target} PRIVATE -Wall ${ARGN})
endfunction()

# cfvl_warnings_strict(<target>): the modem and our code. Upstream builds the
# modem with -Wall -Werror -Wno-unused-const-variable
# (modem_simulator/BUILD.bazel). gcc's -Wall also enables warnings that
# clang's -Wall, the upstream compiler, does not; those stay warnings under gcc
# (docs/building.md).
set(CFVL_GCC_ONLY_WARNINGS)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  set(CFVL_GCC_ONLY_WARNINGS -Wno-error=sign-compare)
endif()
function(cfvl_warnings_strict target)
  target_compile_options(${target} PRIVATE
    -Wall -Werror -Wno-unused-const-variable ${CFVL_GCC_ONLY_WARNINGS})
endfunction()

# The sources include each other as cuttlefish/host/commands/modem_simulator/...
# (their path in the Cuttlefish tree). That path is mapped to src/modem.
set(CFVL_INCLUDE_SHIM ${CMAKE_CURRENT_BINARY_DIR}/include-shim)
file(MAKE_DIRECTORY ${CFVL_INCLUDE_SHIM}/cuttlefish/host/commands)
file(CREATE_LINK ${CMAKE_CURRENT_SOURCE_DIR}/src/modem
     ${CFVL_INCLUDE_SHIM}/cuttlefish/host/commands/modem_simulator SYMBOLIC)

set(CF_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cuttlefish)

# Vendored headers are SYSTEM includes for their users: their warnings belong
# to upstream code and are not turned into errors in the modem build.

# --- libbase subset (Cuttlefish base/cvd/libbase at v1.57.15).
add_library(cfvl_posix_strerror STATIC ${CF_DIR}/libbase/posix_strerror_r.cpp)
# Selects the POSIX signature of strerror_r (libbase/BUILD.bazel).
target_compile_definitions(cfvl_posix_strerror PRIVATE _POSIX_C_SOURCE=200112)
target_link_libraries(cfvl_posix_strerror PRIVATE cfvl_copts)
cfvl_warnings_vendored(cfvl_posix_strerror)

add_library(cfvl_libbase STATIC
  ${CF_DIR}/libbase/cmsg.cpp
  ${CF_DIR}/libbase/file.cpp
  ${CF_DIR}/libbase/logging.cpp
  ${CF_DIR}/libbase/stringprintf.cpp
  ${CF_DIR}/libbase/strings.cpp
  ${CF_DIR}/libbase/threads.cpp)
target_include_directories(cfvl_libbase
  SYSTEM PUBLIC ${CF_DIR}/libbase/include
  PRIVATE ${CF_DIR}/android)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  # libbase/BUILD.bazel
  cfvl_warnings_vendored(cfvl_libbase
    -Wno-vla-cxx-extension -Wno-c99-designator -Wno-unused-function
    -Wno-thread-safety)
else()
  cfvl_warnings_vendored(cfvl_libbase)
endif()
target_link_libraries(cfvl_libbase
  PRIVATE cfvl_copts cfvl_posix_strerror
  PUBLIC PkgConfig::FMT)

# --- Cuttlefish library subset, with src/seam.
add_library(cfvl_cuttlefish STATIC
  ${CF_DIR}/cuttlefish/ansi_codes/ansi_codes.cc
  ${CF_DIR}/cuttlefish/ansi_codes/should_color.cc
  ${CF_DIR}/cuttlefish/common/libs/fs/fd.cc
  ${CF_DIR}/cuttlefish/common/libs/fs/scoped_mmap.cc
  ${CF_DIR}/cuttlefish/common/libs/fs/shared_buf.cc
  ${CF_DIR}/cuttlefish/common/libs/fs/shared_fd.cpp
  ${CF_DIR}/cuttlefish/common/libs/utils/environment.cpp
  ${CF_DIR}/cuttlefish/common/libs/utils/known_paths.cpp
  ${CF_DIR}/cuttlefish/common/libs/utils/tee_logging.cpp
  ${CF_DIR}/cuttlefish/files/file_exists.cc
  ${CF_DIR}/cuttlefish/io/io.cc
  ${CF_DIR}/cuttlefish/posix/readlink.cc
  ${CF_DIR}/cuttlefish/posix/realpath.cc
  ${CF_DIR}/cuttlefish/posix/strerror.cc
  ${CF_DIR}/cuttlefish/result/error_type.cc
  # Upstream functions copied out of files.cpp and proc_file_utils.cc.
  src/seam/files_subset.cpp
  src/seam/proc_file_utils_subset.cpp)
target_include_directories(cfvl_cuttlefish SYSTEM PUBLIC
  ${CF_DIR}
  ${TL_EXPECTED_INCLUDE_DIR})
target_link_libraries(cfvl_cuttlefish
  PRIVATE cfvl_copts
  PUBLIC
    cfvl_libbase
    PkgConfig::FMT
    PkgConfig::JSONCPP
    absl::check
    absl::log_globals
    absl::log_initialize
    absl::log
    absl::log_entry
    absl::log_severity
    absl::log_sink
    absl::log_sink_registry
    absl::status
    absl::str_format
    absl::strings
    Threads::Threads)
cfvl_warnings_vendored(cfvl_cuttlefish)

# --- Reader of the Cuttlefish instance configuration (our code).
add_library(cfvl_config STATIC src/config/instance_config.cpp)
target_include_directories(cfvl_config PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(cfvl_config PRIVATE cfvl_copts PUBLIC cfvl_cuttlefish)
cfvl_warnings_strict(cfvl_config)

# --- modem_core: everything of the modem but main(), for the binary and the
# tests.
file(GLOB MODEM_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/src/modem/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/modem/*.cc)
list(REMOVE_ITEM MODEM_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/modem/main.cpp)
add_library(modem_core STATIC ${MODEM_SOURCES})
target_include_directories(modem_core PUBLIC ${CFVL_INCLUDE_SHIM})
target_link_libraries(modem_core
  PRIVATE cfvl_copts
  PUBLIC
    cfvl_config
    cfvl_cuttlefish
    PkgConfig::MBIM
    PkgConfig::GIO
    PkgConfig::TINYXML2
    absl::str_format
    absl::strings)
cfvl_warnings_strict(modem_core)

# The file is named modem_simulator: the log tag of every line is the name of
# the executable file (tee_logging.cpp), and upstream's is modem_simulator.
add_executable(modem-mbim src/modem/main.cpp)
set_target_properties(modem-mbim PROPERTIES OUTPUT_NAME modem_simulator)
target_link_libraries(modem-mbim PRIVATE cfvl_copts modem_core PkgConfig::GFLAGS)
cfvl_warnings_strict(modem-mbim)
