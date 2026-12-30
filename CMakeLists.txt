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
pkg_check_modules(SECCOMP REQUIRED IMPORTED_TARGET libseccomp)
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

# --- Instance number and config file path from the environment (our code).
# Standard library only: shared by the modem's config reader and the
# dispatchers, which link nothing but glibc dynamically.
add_library(cfvl_instance_env STATIC src/config/instance_env.cpp)
target_include_directories(cfvl_instance_env
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(cfvl_instance_env PRIVATE cfvl_copts)
cfvl_warnings_strict(cfvl_instance_env)

# --- Reader of the Cuttlefish instance configuration (our code).
add_library(cfvl_config STATIC src/config/instance_config.cpp)
target_include_directories(cfvl_config PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(cfvl_config
  PRIVATE cfvl_copts
  PUBLIC cfvl_cuttlefish cfvl_instance_env)
cfvl_warnings_strict(cfvl_config)

# --- The modem's own sandbox: Landlock, seccomp, no_new_privs (our code,
# docs/sandbox.md). Landlock is used through its system calls and the kernel
# uapi header; seccomp through libseccomp.
add_library(cfvl_sandbox STATIC src/sandbox/modem_sandbox.cpp)
target_include_directories(cfvl_sandbox PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(cfvl_sandbox
  PRIVATE cfvl_copts
  PUBLIC PkgConfig::SECCOMP PkgConfig::FMT)
cfvl_warnings_strict(cfvl_sandbox)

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
target_link_libraries(modem-mbim
  PRIVATE cfvl_copts modem_core cfvl_sandbox PkgConfig::GFLAGS)
cfvl_warnings_strict(modem-mbim)

# --- Dispatchers (docs/activation.md): the farm's bin/modem_simulator and
# bin/webRTC. Our code, the C++ standard library (linked statically, as
# libgcc) and glibc: nothing else, so that a dispatcher starts fast and
# depends on no library version.
set(CFVL_PREFIX "/usr/lib/cuttlefish-virtuallte" CACHE STRING
  "Installation directory of cuttlefish-virtuallte (bin/, dispatch/, compat/)")
# The package version. A farm records the version that made it and the
# dispatchers refuse another one (docs/farm.md): the package build must set
# it to the Debian version.
set(CFVL_VERSION "0.1.0~dev" CACHE STRING
  "cuttlefish-virtuallte version (the Debian package version)")
add_library(cfvl_dispatch STATIC
  src/dispatch/activation.cpp
  src/dispatch/alsa.cpp
  src/dispatch/compat.cpp
  src/dispatch/debversion.cpp
  src/dispatch/dispatcher.cpp
  src/dispatch/farm.cpp
  src/dispatch/files.cpp
  src/dispatch/host.cpp
  src/dispatch/json.cpp
  src/dispatch/locks.cpp
  src/dispatch/native_detect.cpp
  src/dispatch/runtime.cpp
  src/dispatch/sha256.cpp
  src/dispatch/sync.cpp)
target_include_directories(cfvl_dispatch
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_include_directories(cfvl_dispatch
  SYSTEM PUBLIC ${TL_EXPECTED_INCLUDE_DIR})
target_compile_definitions(cfvl_dispatch PUBLIC CFVL_PREFIX="${CFVL_PREFIX}"
  CFVL_VERSION="${CFVL_VERSION}")
target_link_libraries(cfvl_dispatch
  PRIVATE cfvl_copts
  PUBLIC cfvl_instance_env)
cfvl_warnings_strict(cfvl_dispatch)

# cfvl_dispatcher(<target> <role> <name> <output dir> [definitions...]): one
# dispatcher binary, named as the program it stands for; role "sync" builds
# cuttlefish-virtuallte-sync, which shares the dispatchers' code and rules.
function(cfvl_dispatcher target role name dir)
  if(role STREQUAL "sync")
    add_executable(${target} src/dispatch/sync_main.cpp)
    target_compile_definitions(${target} PRIVATE ${ARGN})
  else()
    add_executable(${target} src/dispatch/main.cpp)
    target_compile_definitions(${target} PRIVATE CFVL_DISPATCH_ROLE=${role}
      ${ARGN})
  endif()
  set_target_properties(${target} PROPERTIES
    OUTPUT_NAME ${name}
    RUNTIME_OUTPUT_DIRECTORY ${dir})
  target_link_libraries(${target} PRIVATE cfvl_copts cfvl_dispatch)
  target_link_options(${target} PRIVATE -static-libstdc++ -static-libgcc)
  cfvl_warnings_strict(${target})
endfunction()
# Role values: cuttlefish::dispatch::Role (0: modem, 1: webRTC).
cfvl_dispatcher(dispatch-modem 0 modem_simulator
  ${CMAKE_CURRENT_BINARY_DIR}/dispatch)
cfvl_dispatcher(dispatch-webrtc 1 webRTC
  ${CMAKE_CURRENT_BINARY_DIR}/dispatch)
# The root-only tool that makes the lock files (src/dispatch/sync.h).
cfvl_dispatcher(dispatch-sync sync cuttlefish-virtuallte-sync
  ${CMAKE_CURRENT_BINARY_DIR}/dispatch)

# --- The farm generator (docs/farm.md): cuttlefish-virtuallte-farm, a user
# tool, linked like the dispatchers.
add_library(cfvl_farm STATIC
  src/farm/farm_host.cpp
  src/farm/gc.cpp
  src/farm/generator.cpp)
target_link_libraries(cfvl_farm PRIVATE cfvl_copts PUBLIC cfvl_dispatch)
cfvl_warnings_strict(cfvl_farm)

# cfvl_farm_tool(<target> <output dir> [definitions...])
function(cfvl_farm_tool target dir)
  add_executable(${target} src/farm/main.cpp)
  target_compile_definitions(${target} PRIVATE ${ARGN})
  set_target_properties(${target} PROPERTIES
    OUTPUT_NAME cuttlefish-virtuallte-farm
    RUNTIME_OUTPUT_DIRECTORY ${dir})
  target_link_libraries(${target} PRIVATE cfvl_copts cfvl_farm)
  target_link_options(${target} PRIVATE -static-libstdc++ -static-libgcc)
  cfvl_warnings_strict(${target})
endfunction()
cfvl_farm_tool(farm-tool ${CMAKE_CURRENT_BINARY_DIR}/farm)

# --- The management CLI (docs/operations.md): cvd-virtuallte, the
# administrator's activation commands and the user's group commands, on
# the dispatchers' and the farm's code. Linked like the dispatchers.
add_library(cfvl_cli STATIC
  src/cli/activation_file.cpp
  src/cli/args.cpp
  src/cli/cli.cpp
  src/cli/cvd.cpp
  src/cli/processes.cpp)
target_link_libraries(cfvl_cli PRIVATE cfvl_copts PUBLIC cfvl_farm)
cfvl_warnings_strict(cfvl_cli)

# cfvl_cli_tool(<target> <output dir> [definitions...])
function(cfvl_cli_tool target dir)
  add_executable(${target} src/cli/main.cpp)
  target_compile_definitions(${target} PRIVATE ${ARGN})
  set_target_properties(${target} PROPERTIES
    OUTPUT_NAME cvd-virtuallte
    RUNTIME_OUTPUT_DIRECTORY ${dir})
  target_link_libraries(${target} PRIVATE cfvl_copts cfvl_cli)
  target_link_options(${target} PRIVATE -static-libstdc++ -static-libgcc)
  cfvl_warnings_strict(${target})
endfunction()
cfvl_cli_tool(cli-tool ${CMAKE_CURRENT_BINARY_DIR}/cli)

# The compatibility manifest (docs/compatibility.md), generated from the
# vendored run_cvd v1.57.15 sources.
set(CFVL_RUN_CVD_LAUNCH
  ${CF_DIR}/cuttlefish/host/commands/run_cvd/launch)
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/compat/manifest.json
  COMMAND ${CMAKE_COMMAND}
    -DTEMPLATE=${CMAKE_CURRENT_SOURCE_DIR}/compat/manifest.json.in
    -DMODEM_SRC=${CFVL_RUN_CVD_LAUNCH}/modem.cpp
    -DSTREAMER_SRC=${CFVL_RUN_CVD_LAUNCH}/streamer.cpp
    -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/compat/manifest.json
    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/generate-compat-manifest.cmake
  DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/compat/manifest.json.in
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/generate-compat-manifest.cmake
    ${CFVL_RUN_CVD_LAUNCH}/modem.cpp
    ${CFVL_RUN_CVD_LAUNCH}/streamer.cpp
  COMMENT "Generating the compatibility manifest")
add_custom_target(compat-manifest ALL
  DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/compat/manifest.json)

# --- Unit tests (src/modem/unittest), run with ctest. One test binary per
# *_test.cpp, as upstream's cf_cc_test rules build them. Tests get the compile
# options of upstream's cf_cc_test (the shared COPTS, no -Werror).
option(BUILD_TESTING "Build the unit tests" ON)
if(BUILD_TESTING)
  enable_testing()
  find_package(GTest REQUIRED)

  set(CFVL_TEST_HOME ${CMAKE_CURRENT_BINARY_DIR}/test-home)
  file(MAKE_DIRECTORY ${CFVL_TEST_HOME})

  # cfvl_modem_test(<name> [libraries...]): builds unittest/<name>.cpp and
  # registers it as one ctest test, so that a binary's test cases share one
  # process (and its per-suite setup), as under Bazel.
  function(cfvl_modem_test name)
    add_executable(${name} src/modem/unittest/${name}.cpp)
    target_link_libraries(${name} PRIVATE
      cfvl_copts modem_core GTest::gtest GTest::gtest_main ${ARGN})
    cfvl_warnings_vendored(${name})
    add_test(NAME ${name} COMMAND ${name})
    # A clean environment, as Bazel's test runner gives: no config file,
    # instance or host-artifact directory inherited from the caller, and an
    # empty HOME, so DefaultHostArtifactsPath() finds nothing the test did
    # not set up.
    set_tests_properties(${name} PROPERTIES
      TIMEOUT 300
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      ENVIRONMENT_MODIFICATION
        "HOME=set:${CFVL_TEST_HOME};ANDROID_HOST_OUT=unset:;CUTTLEFISH_CONFIG_FILE=unset:;CUTTLEFISH_INSTANCE=unset:;USER=unset:;CFVL_MODEM_SANDBOX=unset:")
  endfunction()

  set(CFVL_MODEM_TESTS
    at_redact_test
    call_audio_notifier_test
    call_audio_socket_test
    command_parser_test
    external_modem_config_test
    mbim_at_test
    mbim_backend_test
    mbim_call_test
    mbim_data_test
    mbim_radio_test
    mbim_registration_test
    mbim_sim_backend_test
    mbim_sim_identity_test
    mbim_sim_pin_test
    mbim_sim_startup_test
    mbim_sim_test
    mbim_sms_backend_test
    mbim_sms_test
    pdu_parser_test)
  foreach(test IN LISTS CFVL_MODEM_TESTS)
    cfvl_modem_test(${test})
  endforeach()
  cfvl_modem_test(service_test PkgConfig::GFLAGS)

  # Binaries with upper bounds on elapsed time: an AT command answered at its
  # 1800 ms deadline and within the HAL's budget (kHalBudget, or 2300 ms), or
  # an answer that must come in under 1000 ms. Under a parallel ctest on a
  # loaded host, CPU starvation alone can break those bounds, so these
  # binaries run alone.
  set_tests_properties(
    mbim_call_test
    mbim_data_test
    mbim_registration_test
    mbim_sim_pin_test
    mbim_sim_startup_test
    mbim_sim_test
    mbim_sms_test
    PROPERTIES RUN_SERIAL TRUE)

  # Runs the modem binary to check that it refuses invalid inputs at startup.
  cfvl_modem_test(call_audio_startup_test)
  add_dependencies(call_audio_startup_test modem-mbim)
  target_compile_definitions(call_audio_startup_test PRIVATE
    CFVL_MODEM_BINARY="$<TARGET_FILE:modem-mbim>")

  # The sandbox: its rules and policy (sandbox_policy_test), its effect on a
  # process (sandbox_apply_test, through the sandbox_probe helper), and the
  # modem binary running sandboxed (sandbox_modem_test).
  function(cfvl_sandbox_test name)
    add_executable(${name} src/sandbox/unittest/${name}.cpp)
    target_link_libraries(${name} PRIVATE
      cfvl_copts cfvl_sandbox GTest::gtest GTest::gtest_main ${ARGN})
    cfvl_warnings_vendored(${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES
      TIMEOUT 300
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      ENVIRONMENT_MODIFICATION
        "HOME=set:${CFVL_TEST_HOME};ANDROID_HOST_OUT=unset:;CUTTLEFISH_CONFIG_FILE=unset:;CUTTLEFISH_INSTANCE=unset:;USER=unset:;CFVL_MODEM_SANDBOX=unset:")
  endfunction()

  add_executable(sandbox_probe src/sandbox/unittest/sandbox_probe.cpp)
  target_link_libraries(sandbox_probe PRIVATE cfvl_copts cfvl_sandbox
    PkgConfig::GIO)
  cfvl_warnings_strict(sandbox_probe)

  cfvl_sandbox_test(sandbox_policy_test)
  target_compile_definitions(sandbox_policy_test PRIVATE
    CFVL_MODEM_ETC_FILES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/src/modem/etc/files")
  cfvl_sandbox_test(sandbox_apply_test)
  add_dependencies(sandbox_apply_test sandbox_probe)
  target_compile_definitions(sandbox_apply_test PRIVATE
    CFVL_SANDBOX_PROBE="$<TARGET_FILE:sandbox_probe>")
  cfvl_sandbox_test(sandbox_modem_test PkgConfig::JSONCPP)
  add_dependencies(sandbox_modem_test modem-mbim)
  target_compile_definitions(sandbox_modem_test PRIVATE
    CFVL_MODEM_BINARY="$<TARGET_FILE:modem-mbim>"
    CFVL_MODEM_ETC_FILES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/src/modem/etc/files")

  # The dispatchers. The test builds read CFVL_TEST_* variables in place of
  # the installed paths, owners and user database (src/dispatch/main.cpp);
  # dispatch_release_test checks that the release builds do not.
  set(CFVL_TEST_DISPATCH_DIR ${CMAKE_CURRENT_BINARY_DIR}/test-dispatch)
  cfvl_dispatcher(test-dispatch-modem 0 modem_simulator
    ${CFVL_TEST_DISPATCH_DIR} CFVL_DISPATCH_TEST_SEAMS)
  cfvl_dispatcher(test-dispatch-webrtc 1 webRTC
    ${CFVL_TEST_DISPATCH_DIR} CFVL_DISPATCH_TEST_SEAMS)
  cfvl_dispatcher(test-dispatch-sync sync cuttlefish-virtuallte-sync
    ${CFVL_TEST_DISPATCH_DIR} CFVL_DISPATCH_TEST_SEAMS)

  cfvl_farm_tool(test-farm-tool ${CFVL_TEST_DISPATCH_DIR}
    CFVL_DISPATCH_TEST_SEAMS)

  # Stands for the official binaries and ours in the dispatcher tests: dumps
  # its argv, environment and descriptors.
  add_executable(dispatch_fake_program
    src/dispatch/unittest/fake_program.cpp)
  target_link_libraries(dispatch_fake_program PRIVATE cfvl_copts)
  cfvl_warnings_strict(dispatch_fake_program)

  function(cfvl_dispatch_test name)
    add_executable(${name} src/dispatch/unittest/${name}.cpp)
    target_link_libraries(${name} PRIVATE
      cfvl_copts cfvl_dispatch GTest::gtest GTest::gtest_main)
    cfvl_warnings_vendored(${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES
      TIMEOUT 300
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      ENVIRONMENT_MODIFICATION
        "HOME=set:${CFVL_TEST_HOME};ANDROID_HOST_OUT=unset:;CUTTLEFISH_CONFIG_FILE=unset:;CUTTLEFISH_INSTANCE=unset:;USER=unset:;CFVL_MODEM_SANDBOX=unset:")
  endfunction()

  cfvl_dispatch_test(dispatch_unit_test)
  add_dependencies(dispatch_unit_test compat-manifest)
  target_compile_definitions(dispatch_unit_test PRIVATE
    CFVL_COMPAT_MANIFEST="${CMAKE_CURRENT_BINARY_DIR}/compat/manifest.json"
    CFVL_FARM_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/src/dispatch/unittest/farm.json")

  # Against the modem sandbox's checks and jsoncpp's output.
  cfvl_dispatch_test(dispatch_crosscheck_test)
  target_link_libraries(dispatch_crosscheck_test PRIVATE
    cfvl_sandbox PkgConfig::JSONCPP)
  add_dependencies(dispatch_crosscheck_test compat-manifest)
  target_compile_definitions(dispatch_crosscheck_test PRIVATE
    CFVL_COMPAT_MANIFEST="${CMAKE_CURRENT_BINARY_DIR}/compat/manifest.json")

  # The lock files, the sync step and the activation records, unprivileged.
  cfvl_dispatch_test(dispatch_locks_test)

  # The same with root's real owners: run as root, in the second pass of
  # scripts/test.sh (label "root"; the first pass excludes it).
  cfvl_dispatch_test(dispatch_root_test)
  add_dependencies(dispatch_root_test test-dispatch-sync)
  target_compile_definitions(dispatch_root_test PRIVATE
    CFVL_TEST_DISPATCH_SYNC="$<TARGET_FILE:test-dispatch-sync>")
  set_tests_properties(dispatch_root_test PROPERTIES LABELS root)

  cfvl_dispatch_test(dispatch_exec_test)
  add_dependencies(dispatch_exec_test
    test-dispatch-modem test-dispatch-webrtc dispatch_fake_program
    compat-manifest)
  target_compile_definitions(dispatch_exec_test PRIVATE
    CFVL_TEST_DISPATCH_MODEM="$<TARGET_FILE:test-dispatch-modem>"
    CFVL_TEST_DISPATCH_WEBRTC="$<TARGET_FILE:test-dispatch-webrtc>"
    CFVL_FAKE_PROGRAM="$<TARGET_FILE:dispatch_fake_program>"
    CFVL_COMPAT_MANIFEST="${CMAKE_CURRENT_BINARY_DIR}/compat/manifest.json")

  # The farm generator, in process and as the command (test build), with
  # the test dispatchers in a generated farm.
  function(cfvl_farm_test name)
    add_executable(${name} src/farm/unittest/${name}.cpp)
    target_link_libraries(${name} PRIVATE
      cfvl_copts cfvl_farm GTest::gtest GTest::gtest_main)
    cfvl_warnings_vendored(${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES
      TIMEOUT 300
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      ENVIRONMENT_MODIFICATION
        "HOME=set:${CFVL_TEST_HOME};XDG_DATA_HOME=unset:;ANDROID_HOST_OUT=unset:;CUTTLEFISH_CONFIG_FILE=unset:;CUTTLEFISH_INSTANCE=unset:;USER=unset:;CFVL_MODEM_SANDBOX=unset:")
  endfunction()

  cfvl_farm_test(farm_test)
  add_dependencies(farm_test test-farm-tool test-dispatch-modem
    test-dispatch-webrtc dispatch_fake_program compat-manifest)
  target_compile_definitions(farm_test PRIVATE
    CFVL_COMPAT_MANIFEST="${CMAKE_CURRENT_BINARY_DIR}/compat/manifest.json"
    CFVL_TEST_FARM_TOOL="$<TARGET_FILE:test-farm-tool>"
    CFVL_TEST_DISPATCH_MODEM="$<TARGET_FILE:test-dispatch-modem>"
    CFVL_TEST_DISPATCH_WEBRTC="$<TARGET_FILE:test-dispatch-webrtc>"
    CFVL_FAKE_PROGRAM="$<TARGET_FILE:dispatch_fake_program>")

  # The management CLI: in process and as the command (test build), with a
  # fake cvd, fake /etc, /run, /proc and installation.
  cfvl_cli_tool(test-cli-tool ${CFVL_TEST_DISPATCH_DIR}
    CFVL_DISPATCH_TEST_SEAMS)
  function(cfvl_cli_test name)
    add_executable(${name} src/cli/unittest/${name}.cpp)
    target_link_libraries(${name} PRIVATE
      cfvl_copts cfvl_cli GTest::gtest GTest::gtest_main)
    cfvl_warnings_vendored(${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES
      TIMEOUT 300
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      ENVIRONMENT_MODIFICATION
        "HOME=set:${CFVL_TEST_HOME};XDG_DATA_HOME=unset:;ANDROID_HOST_OUT=unset:;CUTTLEFISH_CONFIG_FILE=unset:;CUTTLEFISH_INSTANCE=unset:;USER=unset:;CFVL_MODEM_SANDBOX=unset:;LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE=unset:")
  endfunction()
  cfvl_cli_test(cli_test)
  add_dependencies(cli_test test-cli-tool cli-tool test-dispatch-modem
    test-dispatch-webrtc dispatch_fake_program compat-manifest)
  target_compile_definitions(cli_test PRIVATE
    CFVL_COMPAT_MANIFEST="${CMAKE_CURRENT_BINARY_DIR}/compat/manifest.json"
    CFVL_TEST_CLI_TOOL="$<TARGET_FILE:test-cli-tool>"
    CFVL_CLI_TOOL="$<TARGET_FILE:cli-tool>"
    CFVL_FLEET_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/src/cli/unittest/fleet-1.57.15.json"
    CFVL_TEST_DISPATCH_MODEM="$<TARGET_FILE:test-dispatch-modem>"
    CFVL_TEST_DISPATCH_WEBRTC="$<TARGET_FILE:test-dispatch-webrtc>"
    CFVL_FAKE_PROGRAM="$<TARGET_FILE:dispatch_fake_program>")
  # The release CLI refuses the user's commands as root, and the test build
  # runs the administrator's with root's real owners: second pass.
  cfvl_cli_test(cli_root_test)
  add_dependencies(cli_root_test test-cli-tool cli-tool compat-manifest)
  target_compile_definitions(cli_root_test PRIVATE
    CFVL_COMPAT_MANIFEST="${CMAKE_CURRENT_BINARY_DIR}/compat/manifest.json"
    CFVL_TEST_CLI_TOOL="$<TARGET_FILE:test-cli-tool>"
    CFVL_CLI_TOOL="$<TARGET_FILE:cli-tool>")
  set_tests_properties(cli_root_test PROPERTIES LABELS root)

  # The farm generator refuses root: run as root, second pass.
  cfvl_farm_test(farm_root_test)
  add_dependencies(farm_root_test test-farm-tool farm-tool)
  target_compile_definitions(farm_root_test PRIVATE
    CFVL_TEST_FARM_TOOL="$<TARGET_FILE:test-farm-tool>"
    CFVL_FARM_TOOL="$<TARGET_FILE:farm-tool>")
  set_tests_properties(farm_root_test PROPERTIES LABELS root)

  # The release dispatchers: dynamic dependencies limited to glibc, and no
  # test seam compiled in.
  add_test(NAME dispatch_release_test
    COMMAND ${CMAKE_COMMAND}
      -DMODEM=$<TARGET_FILE:dispatch-modem>
      -DWEBRTC=$<TARGET_FILE:dispatch-webrtc>
      -DSYNC=$<TARGET_FILE:dispatch-sync>
      -DFARM=$<TARGET_FILE:farm-tool>
      -DCLI=$<TARGET_FILE:cli-tool>
      -DTEST_BINARY=$<TARGET_FILE:test-dispatch-modem>
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check-release-dispatchers.cmake)

  # The mobile data program (Python): a fake UE and a fake ip(8).
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_test(NAME data_test
    COMMAND ${Python3_EXECUTABLE} -I
      ${CMAKE_CURRENT_SOURCE_DIR}/src/data/unittest/data_test.py
      ${CMAKE_CURRENT_SOURCE_DIR}/src/data/cuttlefish-virtuallte-data)
  set_tests_properties(data_test PROPERTIES TIMEOUT 60)

  # The XML files installed with the modem, parsed with the system tinyxml2.
  cfvl_modem_test(shipped_files_test)
  target_compile_definitions(shipped_files_test PRIVATE
    CFVL_MODEM_ETC_FILES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/src/modem/etc/files")
endif()
