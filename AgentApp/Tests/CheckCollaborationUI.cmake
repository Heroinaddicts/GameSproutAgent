string(RANDOM LENGTH 12 ALPHABET ABCDEFGHJKLMNPQRSTUVWXYZ23456789 run)
set(root "${scratch}/${run}")
set(profile "${root}/profile")
set(plugins "${root}/plugins")
file(MAKE_DIRECTORY "${profile}" "${root}/game" "${root}/other" "${plugins}/Logic/View")
find_program(git git REQUIRED)
execute_process(COMMAND "${git}" -C "${root}/game" init -q COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${git}" -C "${root}/other" init -q COMMAND_ERROR_IS_FATAL ANY)
include("${CMAKE_CURRENT_LIST_DIR}/FixturePlugins.cmake")
file(WRITE "${profile}/projects.json"
    "{\"version\":1,\"activeProject\":\"game\",\"projects\":[{\"id\":\"game\",\"name\":\"GameSprout\",\"path\":\"${root}/game\"},{\"id\":\"other\",\"name\":\"Other\",\"path\":\"${root}/other\"}]}")
file(WRITE "${profile}/sessions.json" [=[
{"version":1,"selected":{"game":"ed","other":"other-ed"},"sessions":[
    {"id":"ed","projectId":"game","name":"Editor","threadId":"","parentSessionId":"4d8f5798-c428-5989-8939-6327864caee5","responsibility":"Editor","relativeDirectories":["."]},
    {"id":"rt","projectId":"game","name":"Runtime","threadId":"","parentSessionId":"4d8f5798-c428-5989-8939-6327864caee5","responsibility":"Runtime","relativeDirectories":["."]},
    {"id":"other-ed","projectId":"other","name":"Editor","threadId":"","parentSessionId":"7251c0b5-b2ce-5ff6-856e-03444463abef","responsibility":"Editor","relativeDirectories":["."]}]}
]=])
set(ENV{AGENTAPP_DATA_DIR} "${profile}")
set(ENV{AGENT_TEST_COLLABORATION_DIR} "${root}")
foreach(pass IN ITEMS first restore)
    set(ENV{AGENT_TEST_COLLABORATION_PASS} "${pass}")
    agent_run_fixture("${plugins}" rc 55)
    file(WRITE "${root}/${pass}.log" "${out}\n${err}")
    if(NOT "${rc}" STREQUAL "0" OR NOT out MATCHES "Verified collaboration desktop")
        message(FATAL_ERROR "Collaboration UI ${pass} failed in ${root} (${rc}):\n${out}\n${err}")
    endif()
endforeach()
message(STATUS "Verified Editor/Runtime collaboration, snapshots and desktop restart in ${root}")
