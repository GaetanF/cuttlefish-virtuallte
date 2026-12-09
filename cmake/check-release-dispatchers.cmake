# Checks the release dispatchers, cuttlefish-virtuallte-sync,
# cuttlefish-virtuallte-farm and cvd-virtuallte (docs/activation.md,
# "Build"; docs/farm.md; docs/operations.md):
# - their only dynamic dependencies are glibc's (libc, libm, the dynamic
#   loader): libstdc++ and libgcc are linked statically;
# - they contain no CFVL_TEST_ string, so no test seam was compiled in. The
#   test build TEST_BINARY, when given, must contain one, which shows the
#   check works; the package build (T10) runs this on its stripped files
#   without it.
#
#   cmake -DMODEM=<path> -DWEBRTC=<path> -DSYNC=<path> -DFARM=<path> \
#     -DCLI=<path> [-DTEST_BINARY=<path>] -P <this file>

foreach(binary IN ITEMS "${MODEM}" "${WEBRTC}" "${SYNC}" "${FARM}" "${CLI}")
  if(binary STREQUAL "")
    message(FATAL_ERROR "MODEM, WEBRTC, SYNC, FARM and CLI are all required")
  endif()
  execute_process(COMMAND readelf -d "${binary}"
    OUTPUT_VARIABLE dynamic RESULT_VARIABLE result)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "readelf -d ${binary} failed")
  endif()
  string(REGEX MATCHALL "\\(NEEDED\\)[^\n]*\\[[^]]*\\]" entries "${dynamic}")
  foreach(entry IN LISTS entries)
    string(REGEX REPLACE ".*\\[([^]]*)\\].*" "\\1" library "${entry}")
    if(NOT library MATCHES "^(libc\\.so\\.6|libm\\.so\\.6|ld-linux-[A-Za-z0-9_-]+\\.so\\.[0-9]+)$")
      message(FATAL_ERROR "${binary} needs ${library}: only glibc may be dynamic")
    endif()
    message(STATUS "${binary}: NEEDED ${library}")
  endforeach()
  file(STRINGS "${binary}" seams REGEX "CFVL_TEST_")
  if(seams)
    message(FATAL_ERROR "${binary} contains a test seam: ${seams}")
  endif()
endforeach()

# The self-check, when a test build is at hand (the build tree's ctest);
# the package build checks its stripped files without one.
if(DEFINED TEST_BINARY AND NOT TEST_BINARY STREQUAL "")
  file(STRINGS "${TEST_BINARY}" seams REGEX "CFVL_TEST_")
  if(NOT seams)
    message(FATAL_ERROR "${TEST_BINARY} has no CFVL_TEST_ string: the seam check finds nothing")
  endif()
endif()
