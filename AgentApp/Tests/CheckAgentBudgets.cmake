string(RANDOM LENGTH 12 run)
set(root "${scratch}/${run}")
file(MAKE_DIRECTORY "${root}/profile/budget" "${root}/plugins/Logic/View" "${root}/plugins/Logic/Module")
get_filename_component(bin "${agent}" DIRECTORY)
file(GLOB module_files "${bin}/Logic/Module/ProjectModule.*" "${bin}/Logic/Module/ContextBudgetModule.*")
file(COPY ${module_files} DESTINATION "${root}/plugins/Logic/Module")
file(COPY "${driver}" DESTINATION "${root}/plugins/Logic/View")
set(ENV{AGENTAPP_DATA_DIR} "${root}/profile")
# Configuration only. This fixture never starts the relay or calls a model.
file(WRITE "${root}/profile/model-services.json" [=[{
    "version": 2, "defaultId": "local", "profiles": [
        {"id":"local","name":"Local","baseUrl":"http://localhost:8082/v1","model":"local"},
        {"id":"large","name":"Large","baseUrl":"https://api.deepseek.com/v1","model":"deepseek-flash"},
        {"id":"small","name":"Small","baseUrl":"https://api.deepseek.com","model":"deepseek-flash",
         "contextWindow":8192,"maxOutputTokens":4096,"outputBudgetTokens":1024}
    ]
}]=])
file(WRITE "${root}/profile/budget/sessions.json" [=[{
    "version": 2,
    "agents": {
        "task-main": {"thread":"task-thread","role":"project_lead","pinnedContext":{"task_id":"first"},
                      "usage":{"id":"a","requests":6,"recovery":"batch","recoveryFormatPassed":true},
                      "taskUsage":{"requests":6,"input":12345,"output":800,"unknown_requests":1,
                                   "held_nano_cny":8000000,"daily_held_nano_cny":13000000}},
        "guardian/task-main": {"role":"guardian","parentAgent":"task-main","pinnedContext":{"task_id":"first"},
                               "usage":{"id":"b","requests":2,"recovery":"checkpoint"},
                               "taskUsage":{"requests":2,"input":1500,"output":101}},
        "work-main": {"thread":"work-thread","role":"component_lead",
                      "pinnedContext":{"session_work":{"number":1,"id":"11111111-1111-1111-1111-111111111111"}},
                      "taskUsage":{"requests":4}},
        "unbound-main": {"thread":"plain-thread","role":"component_lead","taskUsage":{"requests":5}},
        "ticket-main": {"thread":"ticket-thread","role":"component_lead",
                        "pinnedContext":{"billing_ticket":7},"taskUsage":{"requests":3}},
        "estimated": {"usage": {"id":"c","recovery":"section_size",
                                "requests": 1, "input": 1234, "output": 0, "countMode": "estimate", "estimateSource": "local"}},
        "service-estimate": {"usage": {"requests": 2, "input": 251, "countMode": "estimate", "estimateSource": "service",
                                       "previousReported": {"input": 250, "output": 0}}},
        "exact": {"usage": {"requests": 1, "input": 252, "countMode": "exact"}},
        "reported": {"usage": {"id":"d","recovery":"repeat_read","recoveryFormatPassed":true,
                               "requests": 1, "input": 250, "output": 0, "countMode": "actual"}},
        "correction": {"usage":{"id":"e0","requests":1,"recovery":"native_correction"}},
        "diagnosis": {"usage":{"id":"e","requests":1,"recovery":"execution_diagnosis"}},
        "candidate": {"usage":{"id":"e1","requests":1,"recovery":"execution_candidate"}},
        "learned": {"usage":{"id":"f","requests":1,"recovery":"execution_learned"}},
        "reuse": {"usage":{"id":"g","requests":1,"recovery":"execution_reuse"}},
        "withdrawn": {"usage":{"id":"h","requests":1,"recovery":"execution_withdrawn"}},
        "uncounted": {"usage": {"requests": 1, "input": 0, "output": 0}},
        "stale": {"usage":{"id":"old","requests":1,"modelRoute":"old-route","recovery":"output_limit","recoveryFormatPassed":true}},
        "rejected": {"usage":{"id":"denied","requests":1,"rejected":true,"recovery":"tool_unavailable"}}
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
