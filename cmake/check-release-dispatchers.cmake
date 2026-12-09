# Checks the release dispatchers and cuttlefish-virtuallte-sync
# (docs/activation.md, "Build"):
# - their only dynamic dependencies are glibc's (libc, libm, the dynamic
#   loader): libstdc++ and libgcc are linked statically;
# - they contain no CFVL_TEST_ string, so no test seam was compiled in. The
#   test build TEST_BINARY must contain one, which shows the check works.
#
#   cmake -DMODEM=<path> -DWEBRTC=<path> -DSYNC=<path> -DTEST_BINARY=<path> \
#     -P <this file>

foreach(binary IN ITEMS "${MODEM}" "${WEBRTC}" "${SYNC}")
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

file(STRINGS "${TEST_BINARY}" seams REGEX "CFVL_TEST_")
if(NOT seams)
  message(FATAL_ERROR "${TEST_BINARY} has no CFVL_TEST_ string: the seam check finds nothing")
endif()
