string(RANDOM LENGTH 12 ALPHABET ABCDEFGHJKLMNPQRSTUVWXYZ23456789 run)
file(TO_CMAKE_PATH "${scratch}" scratch)
set(root "${scratch}/${run}")
set(plugins "${root}/plugins")
file(MAKE_DIRECTORY "${root}/project" "${root}/profile" "${plugins}/Logic/Module")
get_filename_component(bin "${agent}" DIRECTORY)
file(COPY "${bin}/Logic/" DESTINATION "${plugins}/Logic" PATTERN "CodexAdapterModule.*" EXCLUDE)
file(COPY "${adapter}" DESTINATION "${plugins}/Logic/Module")
file(COPY "${driver}" DESTINATION "${plugins}/Logic/View")
set(ENV{AGENTAPP_DATA_DIR} "${root}/profile")
file(WRITE "${root}/profile/projects.json"
    "{\"version\":1,\"activeProject\":\"p\",\"projects\":[{\"id\":\"p\",\"name\":\"Project\",\"path\":\"${root}/project\"}]}")
file(WRITE "${root}/profile/sessions.json" [=[
{"version":1,"selected":{},"sessions":[{"id":"failed-session","projectId":"p","name":"Failed","threadId":"failed-thread"}]}
]=])
foreach(pass IN ITEMS first restore)
    set(ENV{AGENT_OUTCOME_PASS} "${pass}")
    execute_process(COMMAND "${agent}" "--plugin-dir=${plugins}" RESULT_VARIABLE code
        OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 65)
    if(NOT "${code}" STREQUAL "0" OR NOT out MATCHES "Verified command outcomes")
        message(FATAL_ERROR "Command outcomes ${pass} failed in ${root} (${code}):\n${out}\n${err}")
    endif()
endforeach()
