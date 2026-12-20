string(RANDOM LENGTH 12 ALPHABET ABCDEFGHJKLMNPQRSTUVWXYZ23456789 run)
set(root "${scratch}/${run}")
set(plugins "${root}/plugins")
set(profile "${root}/profile")
file(MAKE_DIRECTORY "${profile}" "${root}/project" "${root}/other" "${plugins}/Logic/View")
file(MAKE_DIRECTORY "${root}/project/Implementation" "${root}/project/Checks")
file(WRITE "${root}/project/Implementation/contract.go" "baseline")
file(WRITE "${root}/project/.gitignore" "tool.cache\n")
file(WRITE "${root}/project/tool.cache" "private")
file(WRITE "${root}/project/.env.local" "sentinel")
file(WRITE "${root}/other/outside.go" "private")
file(CREATE_LINK "${root}/other/outside.go" "${root}/project/Implementation/external.go" SYMBOLIC RESULT optional_link)
find_program(git git REQUIRED)
execute_process(COMMAND "${git}" -C "${root}/project" init -q COMMAND_ERROR_IS_FATAL ANY)
include("${CMAKE_CURRENT_LIST_DIR}/FixturePlugins.cmake")
file(WRITE "${profile}/projects.json"
    "{\"version\":1,\"activeProject\":\"p\",\"projects\":[{\"id\":\"p\",\"name\":\"Project\",\"path\":\"${root}/project\"},{\"id\":\"q\",\"name\":\"Other\",\"path\":\"${root}/other\"}]}")
file(WRITE "${profile}/sessions.json" [=[
{"version":1,"selected":{"p":"editor"},"sessions":[
 {"id":"0147f4ef-98a1-547f-9bcb-a0d497a31c73","projectId":"p","name":"Lead","threadId":"lead-thread","parentSessionId":"","responsibility":"Coordinate","relativeDirectory":".","relativeDirectories":["."]},
 {"id":"editor","projectId":"p","name":"Editor","threadId":"","parentSessionId":"0147f4ef-98a1-547f-9bcb-a0d497a31c73","responsibility":"Editor","relativeDirectories":["."]},
 {"id":"runtime","projectId":"p","name":"Runtime","threadId":"","parentSessionId":"0147f4ef-98a1-547f-9bcb-a0d497a31c73","responsibility":"Runtime","relativeDirectories":["."]},
 {"id":"foundation","projectId":"p","name":"Foundation","threadId":"","parentSessionId":"0147f4ef-98a1-547f-9bcb-a0d497a31c73","responsibility":"Foundation","relativeDirectories":["."]},
 {"id":"impl-sandbox","projectId":"p","name":"Impl sandbox","threadId":"","parentSessionId":"0147f4ef-98a1-547f-9bcb-a0d497a31c73","responsibility":"Implement","relativeDirectory":"Implementation","relativeDirectories":["Implementation"]},
 {"id":"test-sandbox","projectId":"p","name":"Test sandbox","threadId":"","parentSessionId":"0147f4ef-98a1-547f-9bcb-a0d497a31c73","responsibility":"Test","relativeDirectory":"Checks","relativeDirectories":["Checks"]},
 {"id":"outside","projectId":"q","name":"Runtime","threadId":"","parentSessionId":"e77c2dee-3776-5cb9-ad26-be9a7b52823d","responsibility":"Runtime","relativeDirectories":["."]}]}
]=])
set(ENV{AGENTAPP_DATA_DIR} "${profile}")
if(WIN32)
    # A launcher and a profile override can use a different case from the files on disk.
    string(TOLOWER "${agent}" agent)
    set(ENV{AGENTAPP_DATA_DIR} "${root}/PROFILE")
endif()
foreach(pass IN ITEMS first restore signed origin workspaces restored-repair-turn workflow workflow-restore)
    set(ENV{AGENT_TEST_COLLABORATION_PASS} "${pass}")
    agent_run_fixture("${plugins}" code 45 MODULES_ONLY)
    if(NOT "${code}" STREQUAL "0" OR NOT out MATCHES "Verified collaboration state")
        message(FATAL_ERROR "Collaboration ${pass} failed in ${root}: ${out}\n${err}")
    endif()
endforeach()
message(STATUS "Verified collaboration and persisted dispatch origins in ${root}")
