string(RANDOM LENGTH 12 ALPHABET ABCDEFGHJKLMNPQRSTUVWXYZ23456789 run)
set(root "${scratch}/${run}")
set(profile "${root}/profile")
set(plugins "${root}/plugins")
file(MAKE_DIRECTORY "${profile}" "${root}/project" "${plugins}/Logic/View")
get_filename_component(bin "${agent}" DIRECTORY)
file(COPY "${bin}/Logic/" DESTINATION "${plugins}/Logic")
file(COPY "${driver}" DESTINATION "${plugins}/Logic/View")
file(WRITE "${profile}/projects.json"
    "{\"version\":1,\"activeProject\":\"p\",\"projects\":[{\"id\":\"p\",\"name\":\"Project\",\"path\":\"${root}/project\"}]}")
file(WRITE "${profile}/sessions.json" [=[
{"version":1,"selected":{},"sessions":[
    {"id":"legacy","projectId":"p","name":"Legacy","threadId":""},
    {"id":"unknown","projectId":"p","name":"Unknown","threadId":"","approvalMode":"unknown-mode"}]}
]=])
set(ENV{AGENTAPP_DATA_DIR} "${profile}")
set(ENV{AGENT_TEST_APPROVAL_MODE_DIR} "${root}")
foreach(pass IN ITEMS first restore)
    set(ENV{AGENT_TEST_APPROVAL_MODE_PASS} "${pass}")
    execute_process(COMMAND "${agent}" "--plugin-dir=${plugins}"
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 55)
    if(NOT "${rc}" STREQUAL "0" OR NOT out MATCHES "Verified approval modes")
        message(FATAL_ERROR "Approval modes ${pass} failed in ${root} (${rc}):\n${out}\n${err}")
    endif()
endforeach()
message(STATUS "Approval modes and rendered menu verified in ${root}")
