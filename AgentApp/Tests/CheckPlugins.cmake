set(root "${fixtures}/valid")
unset(ENV{AGENT_TEST_FAIL_VIEW})
unset(ENV{AGENT_TEST_OLD_API})
unset(ENV{AGENT_TEST_WRONG_ABI})
if(scenario STREQUAL "Rollback")
    set(ENV{AGENT_TEST_FAIL_VIEW} 1)
elseif(scenario STREQUAL "ApiMismatch")
    set(ENV{AGENT_TEST_OLD_API} 1)
elseif(scenario STREQUAL "AbiMismatch")
    set(ENV{AGENT_TEST_WRONG_ABI} 1)
endif()

execute_process(
    COMMAND "${agent}" --smoke-test "--plugin-dir=${root}"
    RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE errors TIMEOUT 75)
if(NOT status MATCHES "^[0-9]+$")
    message(FATAL_ERROR "Agent did not exit normally: ${status}\n${output}\n${errors}")
endif()
if(scenario STREQUAL "Lifecycle" AND NOT status EQUAL 0)
    message(FATAL_ERROR "Agent exited with ${status}: ${output}\n${errors}")
elseif(NOT scenario STREQUAL "Lifecycle" AND status EQUAL 0)
    message(FATAL_ERROR "Agent accepted an invalid plugin or a failed launch: ${output}")
endif()

if(scenario STREQUAL "AbiMismatch")
    if(output MATCHES "probe[.]" OR NOT errors MATCHES "TraceModule" OR NOT errors MATCHES "ABI mismatch")
        message(FATAL_ERROR "Expected rejection before plugin entry: ${output}\n${errors}")
    endif()
    return()
endif()

if(scenario STREQUAL "ApiMismatch")
    if(output MATCHES "probe[.]" OR
       NOT errors MATCHES "TraceModule" OR NOT errors MATCHES "API version 0")
        message(FATAL_ERROR "Expected the incompatible TraceModule to be rejected before GetAgentModule: ${output}\n${errors}")
    endif()
    return()
endif()

set(expected
    probe.module.entry
    probe.module.before probe.view.before
    probe.module.initialize probe.module.initialized-callback
    probe.view.initialize probe.module.view-initialized probe.view.initialized-callback
    probe.module.launch probe.module.launched-callback probe.view.launch)
if(scenario STREQUAL "Lifecycle")
    list(APPEND expected probe.view.launched-callback
        probe.module.launch-finished probe.view.launch-finished probe.view.show
        probe.module.increment probe.view.event
        probe.module.update probe.view.update probe.view.hide)
endif()
list(APPEND expected probe.view.release probe.module.release)
string(REGEX MATCHALL "probe[.][a-z.-]+" observed "${output}")
if(NOT "${observed}" STREQUAL "${expected}")
    message(FATAL_ERROR "Unexpected trace for ${scenario}.\nExpected: ${expected}\nActual: ${observed}\n${output}\n${errors}")
endif()
