string(RANDOM LENGTH 12 ALPHABET ABCDEFGHJKLMNPQRSTUVWXYZ23456789 run)
file(TO_CMAKE_PATH "${scratch}" scratch)
set(root "${scratch}/${run}")
set(plugins "${root}/plugins")
file(MAKE_DIRECTORY "${root}/project" "${root}/profile" "${plugins}/Logic/Module")
include("${CMAKE_CURRENT_LIST_DIR}/FixturePlugins.cmake")
set(ENV{AGENTAPP_DATA_DIR} "${root}/profile")
file(WRITE "${root}/profile/projects.json"
    "{\"version\":1,\"activeProject\":\"p\",\"projects\":[{\"id\":\"p\",\"name\":\"Project\",\"path\":\"${root}/project\"}]}")
file(WRITE "${root}/profile/sessions.json" [=[
{"version":1,"selected":{},"sessions":[{"id":"failed-session","projectId":"p","name":"Failed","threadId":"failed-thread","parentSessionId":"0147f4ef-98a1-547f-9bcb-a0d497a31c73","responsibility":"Failed","relativeDirectories":["."]}]}
]=])
foreach(pass IN ITEMS first restore)
    set(ENV{AGENT_OUTCOME_PASS} "${pass}")
    agent_run_fixture("${plugins}" code 65 TEST_ADAPTER)
    if(NOT "${code}" STREQUAL "0" OR NOT out MATCHES "Verified command outcomes")
        message(FATAL_ERROR "Command outcomes ${pass} failed in ${root} (${code}):\n${out}\n${err}")
    endif()
endforeach()
