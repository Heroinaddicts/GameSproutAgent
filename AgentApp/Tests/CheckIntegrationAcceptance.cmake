string(RANDOM LENGTH 12 ALPHABET ABCDEFGHJKLMNPQRSTUVWXYZ23456789 run)
set(root "${scratch}/${run}")
set(plugins "${root}/plugins")
set(profile "${root}/profile")
set(project "${root}/project")
file(MAKE_DIRECTORY "${plugins}/Logic/View" "${profile}" "${project}/Implementation" "${project}/Checks")
get_filename_component(bin "${agent}" DIRECTORY)
file(COPY "${bin}/Logic/Module" DESTINATION "${plugins}/Logic")
file(COPY "${driver}" DESTINATION "${plugins}/Logic/View")

# Keep the project independent of the build tree's Git ignore rules.
find_program(git git REQUIRED)
execute_process(COMMAND "${git}" -C "${project}" init -q COMMAND_ERROR_IS_FATAL ANY)
file(WRITE "${project}/go.mod" "module fixture\n\ngo 1.21\n")
file(WRITE "${profile}/projects.json"
    "{\"version\":1,\"activeProject\":\"p\",\"projects\":[{\"id\":\"p\",\"name\":\"Project\",\"path\":\"${project}\"}]}")
file(WRITE "${profile}/sessions.json" [=[
{"version":1,"selected":{"p":"0147f4ef-98a1-547f-9bcb-a0d497a31c73"},"sessions":[
 {"id":"0147f4ef-98a1-547f-9bcb-a0d497a31c73","projectId":"p","name":"Lead","threadId":"lead-thread","parentSessionId":"","responsibility":"Coordinate","relativeDirectory":".","relativeDirectories":["."]},
 {"id":"impl","projectId":"p","name":"Implementation","threadId":"","parentSessionId":"0147f4ef-98a1-547f-9bcb-a0d497a31c73","responsibility":"Implement","relativeDirectory":"Implementation","relativeDirectories":["Implementation"]},
 {"id":"tests","projectId":"p","name":"Checks","threadId":"","parentSessionId":"0147f4ef-98a1-547f-9bcb-a0d497a31c73","responsibility":"Verify","relativeDirectory":"Checks","relativeDirectories":["Checks"]}]}
]=])

set(ENV{AGENTAPP_DATA_DIR} "${profile}")
foreach(pass IN ITEMS deliver retest restore)
    set(ENV{AGENT_TEST_ACCEPTANCE_PASS} "${pass}")
    execute_process(COMMAND "${agent}" "--plugin-dir=${plugins}" RESULT_VARIABLE code
        OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 45)
    if(NOT "${code}" STREQUAL "0" OR NOT out MATCHES "Verified integration acceptance")
        message(FATAL_ERROR "Integration acceptance ${pass} failed in ${root}: ${out}\n${err}")
    endif()
endforeach()
