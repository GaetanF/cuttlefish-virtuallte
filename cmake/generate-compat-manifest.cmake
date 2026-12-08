# Generates the host-artifact compatibility manifest (docs/compatibility.md).
#
#   cmake -DTEMPLATE=<compat/manifest.json.in> -DMODEM_SRC=<modem.cpp>
#         -DSTREAMER_SRC=<streamer.cpp> -DOUTPUT=<manifest.json>
#         -P generate-compat-manifest.cmake
#
# The argv flags are extracted from the vendored run_cvd v1.57.15 sources:
# every "-<flag>=" or "--<flag>=" string literal in the AddParameter calls
# that build the modem_simulator command (modem.cpp: `cmd`) and the webRTC
# command (streamer.cpp: `webrtc`, `webrtc_cmd` and `cmd`, the latter in
# StreamerSockets::AppendCommandArguments, which is given the webRTC
# command). The other commands of streamer.cpp (`sig_proxy`, the custom
# action servers' `command`) are not webRTC's. Conditional flags are
# included: the set is every flag run_cvd can pass, whatever the instance's
# configuration.

foreach(var TEMPLATE MODEM_SRC STREAMER_SRC OUTPUT)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "${var} is not set")
  endif()
endforeach()

# Flags of the AddParameter calls on the given receivers, sorted, as a JSON
# list body ("a", "b").
function(extract_flags file receivers out)
  file(READ "${file}" content)
  string(REGEX MATCHALL
    "[^A-Za-z0-9_](${receivers})\\.AddParameter\\([^;]*;" calls "${content}")
  set(flags)
  foreach(call IN LISTS calls)
    string(REGEX MATCHALL "\"--?[A-Za-z0-9_]+=" literals "${call}")
    foreach(literal IN LISTS literals)
      string(REGEX REPLACE "^\"--?([A-Za-z0-9_]+)=$" "\\1" flag "${literal}")
      list(APPEND flags "${flag}")
    endforeach()
  endforeach()
  list(REMOVE_DUPLICATES flags)
  list(SORT flags)
  list(LENGTH flags count)
  if(count EQUAL 0)
    message(FATAL_ERROR "no flag found in ${file}")
  endif()
  list(TRANSFORM flags PREPEND "\"")
  list(TRANSFORM flags APPEND "\"")
  list(JOIN flags ", " json)
  set(${out} "${json}" PARENT_SCOPE)
endfunction()

extract_flags("${MODEM_SRC}" "cmd" MODEM_FLAGS)
extract_flags("${STREAMER_SRC}" "cmd|webrtc|webrtc_cmd" WEBRTC_FLAGS)

set(MODEM_SOURCE "base/cvd/cuttlefish/host/commands/run_cvd/launch/modem.cpp")
set(STREAMER_SOURCE
  "base/cvd/cuttlefish/host/commands/run_cvd/launch/streamer.cpp")
configure_file("${TEMPLATE}" "${OUTPUT}" @ONLY)
