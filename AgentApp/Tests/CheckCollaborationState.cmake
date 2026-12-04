string(RANDOM LENGTH 12 ALPHABET ABCDEFGHJKLMNPQRSTUVWXYZ23456789 run)
set(root "${scratch}/${run}")
set(plugins "${root}/plugins")
set(profile "${root}/profile")
file(MAKE_DIRECTORY "${profile}" "${root}/project" "${root}/other" "${plugins}/Logic/View")
get_filename_component(bin "${agent}" DIRECTORY)
file(COPY "${bin}/Logic/Module" DESTINATION "${plugins}/Logic")
file(COPY "${driver}" DESTINATION "${plugins}/Logic/View")
file(WRITE "${profile}/projects.json"
    "{\"version\":1,\"activeProject\":\"p\",\"projects\":[{\"id\":\"p\",\"name\":\"Project\",\"path\":\"${root}/project\"},{\"id\":\"q\",\"name\":\"Other\",\"path\":\"${root}/other\"}]}")
file(WRITE "${profile}/sessions.json" [=[
{"version":1,"selected":{},"sessions":[
 {"id":"editor","projectId":"p","name":"Editor","threadId":""},
 {"id":"runtime","projectId":"p","name":"Runtime","threadId":""},
 {"id":"foundation","projectId":"p","name":"Foundation","threadId":""},
 {"id":"outside","projectId":"q","name":"Runtime","threadId":""}]}
]=])
set(ENV{AGENTAPP_DATA_DIR} "${profile}")
foreach(pass IN ITEMS first restore signed)
    set(ENV{AGENT_TEST_COLLABORATION_PASS} "${pass}")
    execute_process(COMMAND "${agent}" "--plugin-dir=${plugins}" RESULT_VARIABLE code
        OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 45)
    if(NOT "${code}" STREQUAL "0" OR NOT out MATCHES "Verified collaboration state")
        message(FATAL_ERROR "Collaboration ${pass} failed in ${root}: ${out}\n${err}")
    endif()
endforeach()
message(STATUS "Verified collaboration across three starts in ${root}")
