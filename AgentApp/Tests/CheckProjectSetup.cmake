cmake_minimum_required(VERSION 3.21)
if(DEFINED mapped_parent)
    execute_process(COMMAND "${python}" -I -B "${CMAKE_CURRENT_LIST_DIR}/MappedProjectFixture.py"
        "${mapped_parent}" "${scratch}" "${CMAKE_COMMAND}" "${CMAKE_CURRENT_LIST_FILE}" "${agent}" "${driver}"
        COMMAND_ERROR_IS_FATAL ANY)
    return()
endif()
string(RANDOM LENGTH 8 ALPHABET ABCDEFGHJKLMNPQRSTUVWXYZ23456789 nonce)
set(run "${scratch}/${nonce}")
set(work "${run}")
if(DEFINED mapped_workspace)
    set(work "${mapped_workspace}")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/FixturePlugins.cmake")
file(MAKE_DIRECTORY "${run}/plugins/Logic/View" "${work}/Empty" "${work}/Engine/Editor"
    "${work}/Engine/Runtime" "${work}/Engine/Shared/Api")
file(WRITE "${work}/not-a-directory" "Existing file, keep intact.")
set(ENV{AGENTAPP_DATA_DIR} "${run}/profile")
set(ENV{AGENT_SETUP_WORK} "${work}")
file(MAKE_DIRECTORY "${run}/profile")
file(WRITE "${run}/profile/model-services.json" [=[
{"version":2,"defaultId":"compact","profiles":[
  {"id":"compact","name":"Small fixture","baseUrl":"http://127.0.0.1:1","model":"small","contextWindow":98304},
  {"id":"long","name":"Long fixture","baseUrl":"http://127.0.0.1:1","model":"long","contextWindow":1048576}
]}
]=])
set(ENV{AGENTAPP_CODEX_EXE} "${run}/unused-codex")
set(ENV{AGENTAPP_PYTHON} "${run}/unused-python")
foreach(pass IN ITEMS create restore reset)
    set(ENV{AGENT_SETUP_PASS} "${pass}")
    # Each process timeout includes cold startup of Qt and the plugins.
    agent_run_fixture("${run}/plugins" status 70)
    if(NOT "${status}" STREQUAL "0" OR NOT out MATCHES "Verified project setup")
        message(FATAL_ERROR "${pass} failed in ${run}: ${status}\n${out}\n${err}")
    endif()
endforeach()
message(STATUS "Verified project creation and restart: ${run}")
