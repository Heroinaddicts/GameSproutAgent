string(RANDOM LENGTH 12 run)
set(root "${scratch}/${run}")
file(MAKE_DIRECTORY "${root}/profile" "${root}/plugins/Logic/View" "${root}/plugins/Logic/Module" "${root}/p" "${root}/q")
get_filename_component(bin "${agent}" DIRECTORY)
file(GLOB modules "${bin}/Logic/Module/ProjectModule.*" "${bin}/Logic/Module/ProjectExecutionModule.*"
    "${bin}/Logic/Module/ContextBudgetModule.*")
file(COPY ${modules} DESTINATION "${root}/plugins/Logic/Module")
file(COPY "${driver}" DESTINATION "${root}/plugins/Logic/View")
file(WRITE "${root}/profile/projects.json" "{\"version\":1,\"activeProject\":\"p\",\"projects\":[{\"id\":\"p\",\"name\":\"p\",\"path\":\"${root}/p\"},{\"id\":\"q\",\"name\":\"q\",\"path\":\"${root}/q\"}]}")
set(ENV{AGENTAPP_DATA_DIR} "${root}/profile")
set(ENV{AGENTAPP_QWEN_BASE_URL} "https://primary.invalid/v1")
set(ENV{AGENTAPP_QWEN_MODEL} "local")
unset(ENV{AGENTAPP_PYTHON})
if(python)
    set(ENV{AGENTAPP_PYTHON} "${python}")
endif()
foreach(pass IN ITEMS before after)
    if(pass STREQUAL "after")
        # A stale budget registry must be republished from the saved serial project mode at startup.
        configure_file("${root}/profile/parallel.json" "${root}/profile/budget/sessions.json" COPYONLY)
    endif()
    set(ENV{AGENT_EXECUTION_RECOVERY} "${pass}")
    execute_process(COMMAND "${agent}" "--plugin-dir=${root}/plugins" RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
    if(NOT "${rc}" STREQUAL "0" OR NOT out MATCHES "Verified execution recovery")
        message(FATAL_ERROR "Project execution recovery ${pass} failed (${rc}) in ${root}: ${out}\n${err}")
    endif()
endforeach()

# Exercise the actual registries published by ContextBudgetModule in both modes.
if(python)
    execute_process(COMMAND "${python}" -B "${CMAKE_CURRENT_LIST_DIR}/LocalAdmissionTests.py"
        "${CMAKE_CURRENT_LIST_DIR}/../Modules/ContextBudgetModule/budget_guard.py" "${root}/profile"
        COMMAND_ERROR_IS_FATAL ANY TIMEOUT 30)
endif()
