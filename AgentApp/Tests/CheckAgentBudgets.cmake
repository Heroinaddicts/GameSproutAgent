string(RANDOM LENGTH 12 run)
set(root "${scratch}/${run}")
file(MAKE_DIRECTORY "${root}/profile/budget" "${root}/plugins/Logic/View" "${root}/plugins/Logic/Module")
get_filename_component(bin "${agent}" DIRECTORY)
file(GLOB module_files "${bin}/Logic/Module/ProjectModule.*" "${bin}/Logic/Module/ContextBudgetModule.*")
file(COPY ${module_files} DESTINATION "${root}/plugins/Logic/Module")
file(COPY "${driver}" DESTINATION "${root}/plugins/Logic/View")
set(ENV{AGENTAPP_DATA_DIR} "${root}/profile")
file(WRITE "${root}/profile/budget/sessions.json" [=[{
    "version": 2,
    "agents": {
        "task-main": {"thread":"task-thread","role":"project_lead","pinnedContext":{"task_id":"first"},
                      "taskUsage":{"requests":6,"input":12345,"output":800}},
        "guardian/task-main": {"role":"guardian","parentAgent":"task-main","pinnedContext":{"task_id":"first"},
                               "taskUsage":{"requests":2,"input":1500,"output":101}},
        "work-main": {"thread":"work-thread","role":"component_lead",
                      "pinnedContext":{"session_work":{"number":1,"id":"11111111-1111-1111-1111-111111111111"}},
                      "taskUsage":{"requests":4}},
        "unbound-main": {"thread":"plain-thread","role":"component_lead","taskUsage":{"requests":5}},
        "estimated": {"usage": {"requests": 1, "input": 1234, "output": 0, "countMode": "estimate", "estimateSource": "local"}},
        "service-estimate": {"usage": {"requests": 2, "input": 251, "countMode": "estimate", "estimateSource": "service",
                                       "previousReported": {"input": 250, "output": 0}}},
        "exact": {"usage": {"requests": 1, "input": 252, "countMode": "exact"}},
        "reported": {"usage": {"requests": 1, "input": 250, "output": 0, "countMode": "actual"}},
        "uncounted": {"usage": {"requests": 1, "input": 0, "output": 0}}
    }
}]=])
unset(ENV{AGENTAPP_QWEN_BASE_URL})
unset(ENV{AGENT_BUDGET_RESTORE})
foreach(pass IN ITEMS create restore_basalt restore_strata)
    if(pass STREQUAL "restore_basalt")
        set(ENV{AGENT_BUDGET_RESTORE} "1")
        set(ENV{AGENTAPP_QWEN_BASE_URL} "http://localhost:8082/v1")
    elseif(pass STREQUAL "restore_strata")
        set(ENV{AGENTAPP_QWEN_BASE_URL} "http://127.0.0.1:8081/v1")
    endif()
    execute_process(COMMAND "${agent}" "--plugin-dir=${root}/plugins" RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
    if(NOT "${rc}" STREQUAL "0" OR NOT out MATCHES "Verified agent budgets")
        message(FATAL_ERROR "Agent budget ${pass} failed (${rc}): ${out}\n${err}")
    endif()
    message(STATUS "${pass} verified role budgets and stored overrides")
endforeach()
