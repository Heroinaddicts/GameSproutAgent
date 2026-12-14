cmake_minimum_required(VERSION 3.21)
string(RANDOM LENGTH 8 ALPHABET ABCDEFGHJKLMNPQRSTUVWXYZ23456789 nonce)
set(run "${scratch}/${nonce}")
get_filename_component(bin "${agent}" DIRECTORY)
file(MAKE_DIRECTORY "${run}/plugins/Logic/View" "${run}/Empty" "${run}/Engine/Editor"
    "${run}/Engine/Runtime" "${run}/Engine/Shared/Api")
file(WRITE "${run}/not-a-directory" "Existing file, keep intact.")
file(COPY "${bin}/Logic/" DESTINATION "${run}/plugins/Logic" FILES_MATCHING PATTERN "*.dll" PATTERN "*.so" PATTERN "*.dylib")
file(COPY "${driver}" DESTINATION "${run}/plugins/Logic/View")
set(ENV{AGENTAPP_DATA_DIR} "${run}/profile")
set(ENV{AGENT_SETUP_WORK} "${run}")
file(MAKE_DIRECTORY "${run}/profile")
file(WRITE "${run}/profile/model-services.json" [=[
{"version":2,"defaultId":"compact","profiles":[
  {"id":"compact","name":"Small fixture","baseUrl":"http://127.0.0.1:1","model":"small","contextWindow":98304},
  {"id":"long","name":"Long fixture","baseUrl":"http://127.0.0.1:1","model":"long","contextWindow":1048576}
]}
]=])
unset(ENV{AGENTAPP_QWEN_BASE_URL})
unset(ENV{AGENTAPP_QWEN_MODEL})
set(ENV{AGENTAPP_CODEX_EXE} "${run}/unused-codex")
set(ENV{AGENTAPP_PYTHON} "${run}/unused-python")
foreach(pass IN ITEMS create restore reset)
    set(ENV{AGENT_SETUP_PASS} "${pass}")
    # Each process timeout includes cold startup of Qt and the plugins.
    execute_process(COMMAND "${agent}" "--plugin-dir=${run}/plugins" RESULT_VARIABLE status
        OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 70)
    if(NOT "${status}" STREQUAL "0" OR NOT out MATCHES "Verified project setup")
        message(FATAL_ERROR "${pass} failed in ${run}: ${status}\n${out}\n${err}")
    endif()
endforeach()
message(STATUS "Verified project creation and restart: ${run}")
