string(RANDOM LENGTH 12 ALPHABET ABCDEFGHJKLMNPQRSTUVWXYZ23456789 run)
set(root "${scratch}/${run}")
set(profile "${root}/profile")
set(plugins "${root}/plugins")
file(MAKE_DIRECTORY "${profile}" "${root}/game" "${root}/other" "${plugins}/Logic/View")
find_program(git git REQUIRED)
execute_process(COMMAND "${git}" -C "${root}/game" init -q COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${git}" -C "${root}/other" init -q COMMAND_ERROR_IS_FATAL ANY)
get_filename_component(bin "${agent}" DIRECTORY)
file(COPY "${bin}/Logic/" DESTINATION "${plugins}/Logic")
file(COPY "${driver}" DESTINATION "${plugins}/Logic/View")
file(WRITE "${profile}/projects.json"
    "{\"version\":1,\"activeProject\":\"game\",\"projects\":[{\"id\":\"game\",\"name\":\"GameSprout\",\"path\":\"${root}/game\"},{\"id\":\"other\",\"name\":\"Other\",\"path\":\"${root}/other\"}]}")
file(WRITE "${profile}/sessions.json" [=[
{"version":1,"selected":{"game":"ed","other":"other-ed"},"sessions":[
    {"id":"ed","projectId":"game","name":"Editor","threadId":""},
    {"id":"rt","projectId":"game","name":"Runtime","threadId":""},
    {"id":"other-ed","projectId":"other","name":"Editor","threadId":""}]}
]=])
set(ENV{AGENTAPP_DATA_DIR} "${profile}")
set(ENV{AGENT_TEST_COLLABORATION_DIR} "${root}")
foreach(pass IN ITEMS first restore)
    set(ENV{AGENT_TEST_COLLABORATION_PASS} "${pass}")
    execute_process(COMMAND "${agent}" "--plugin-dir=${plugins}" RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 55)
    file(WRITE "${root}/${pass}.log" "${out}\n${err}")
    if(NOT "${rc}" STREQUAL "0" OR NOT out MATCHES "Verified collaboration desktop")
        message(FATAL_ERROR "Collaboration UI ${pass} failed in ${root} (${rc}):\n${out}\n${err}")
    endif()
endforeach()
message(STATUS "Verified Editor/Runtime collaboration, snapshots and desktop restart in ${root}")
