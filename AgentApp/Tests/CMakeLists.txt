set(plugin_test_dir "${CMAKE_CURRENT_BINARY_DIR}/plugins/$<CONFIG>")
find_package(Qt6 REQUIRED COMPONENTS Widgets)
if(NOT IS_ABSOLUTE "${AGENTAPP_CODEX_PYTHON}")
    message(FATAL_ERROR "Tests require the launcher's absolute Python interpreter path.")
endif()

function(add_fixture target source plugin_dir output_name)
    add_library(${target} MODULE ${source})
    target_link_libraries(${target} PRIVATE AgentApp::LauncherApi)
    set_target_properties(${target} PROPERTIES
        PREFIX "" OUTPUT_NAME "${output_name}"
        LIBRARY_OUTPUT_DIRECTORY "${plugin_test_dir}/${plugin_dir}"
        RUNTIME_OUTPUT_DIRECTORY "${plugin_test_dir}/${plugin_dir}")
endfunction()

add_fixture(AgentTestModule TraceModule.cpp valid/Logic/Module TraceModule)
target_sources(AgentTestModule PRIVATE ITraceModule.h)
set_property(TARGET AgentTestModule PROPERTY FOLDER Module)
add_fixture(AgentTestView TraceView.cpp valid/Logic/View TraceView)
target_sources(AgentTestView PRIVATE TracePanel.ui)
source_group("" FILES TraceModule.cpp ITraceModule.h TraceView.cpp TracePanel.ui)
target_link_libraries(AgentTestView PRIVATE Qt6::Widgets)
set_target_properties(AgentTestView PROPERTIES AUTOUIC ON FOLDER View)

foreach(scenario IN ITEMS Lifecycle Rollback ApiMismatch AbiMismatch)
    add_test(NAME Agent.Plugins.${scenario}
        COMMAND "${CMAKE_COMMAND}"
            "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
            "-Dfixtures=${plugin_test_dir}"
            "-Dscenario=${scenario}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckPlugins.cmake")
    set_tests_properties(Agent.Plugins.${scenario} PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 90)
endforeach()

add_executable(AgentCodexTransportTests CodexTransportTests.cpp ../Modules/CodexAdapterModule/CodexTransport.cpp)
target_include_directories(AgentCodexTransportTests PRIVATE ../Modules/CodexAdapterModule)
add_test(NAME Agent.Execution.CodexTransport COMMAND AgentCodexTransportTests)
set_tests_properties(Agent.Execution.CodexTransport PROPERTIES TIMEOUT 45)
add_executable(AgentCodexExecutableTests CodexExecutableTests.cpp)
target_include_directories(AgentCodexExecutableTests PRIVATE ../Modules/CodexAdapterModule)
add_test(NAME Agent.Execution.CodexExecutable COMMAND AgentCodexExecutableTests)
set_tests_properties(Agent.Execution.CodexExecutable PROPERTIES TIMEOUT 15)
if(WIN32)
    target_link_libraries(AgentCodexExecutableTests PRIVATE bcrypt)
    target_link_libraries(AgentCodexTransportTests PRIVATE bcrypt)
endif()
foreach(driver IN ITEMS AgentCodexTransportTests AgentCodexExecutableTests)
    target_compile_features(${driver} PRIVATE cxx_std_20)
    target_link_libraries(${driver} PRIVATE Qt6::Core AgentApp::LauncherApi)
    target_compile_options(${driver} PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    set_target_properties(${driver} PROPERTIES FOLDER "Module/Tests" RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
endforeach()

add_executable(AgentExecutionProtocolHost ExecutionProtocolHost.cpp)
target_compile_features(AgentExecutionProtocolHost PRIVATE cxx_std_20)
set_target_properties(AgentExecutionProtocolHost PROPERTIES FOLDER "Module/Tests")
if(MINGW)
    target_link_options(AgentExecutionProtocolHost PRIVATE -municode)
endif()

# Python helpers import only sibling fixture modules. Use the same interpreter
# as the launcher, with site customisation and Python environment overrides off.
set(test_python "${AGENTAPP_CODEX_PYTHON}" -E -S -B)
set(test_codex_exe "$<TARGET_FILE_DIR:AgentApp>/codex-runtime/codex${CMAKE_EXECUTABLE_SUFFIX}")
add_test(NAME Agent.Tests.HostIsolation COMMAND ${test_python}
    "${CMAKE_CURRENT_SOURCE_DIR}/CheckHostIsolation.py" "$<TARGET_FILE:AgentApp>" "$<TARGET_FILE:AgentAppTestHost>")
set_tests_properties(Agent.Tests.HostIsolation PROPERTIES TIMEOUT 15)
add_test(NAME Agent.Tests.CodexDeployment COMMAND "${AGENTAPP_CODEX_PYTHON}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/CodexDeploymentTests.py" --verifier "$<TARGET_FILE:AgentCodexExecutableTests>")
set_tests_properties(Agent.Tests.CodexDeployment PROPERTIES TIMEOUT 30)

add_fixture(AgentProfileExitWriter ProfileExitWriter.cpp profile-exit AProfileExitWriter)
target_link_libraries(AgentProfileExitWriter PRIVATE Qt6::Core)
add_test(NAME Agent.Execution.ProfileExit COMMAND ${test_python}
    "${CMAKE_CURRENT_SOURCE_DIR}/CheckProfileExit.py" "$<TARGET_FILE:AgentAppTestHost>"
    "$<TARGET_FILE:AgentProfileExitWriter>" "${CMAKE_CURRENT_BINARY_DIR}/profile-exit/$<CONFIG>")
set_tests_properties(Agent.Execution.ProfileExit PROPERTIES TIMEOUT 90)

function(add_desktop_test name driver script timeout)
    add_fixture(${driver} ${driver}.cpp ${driver} Z${driver})
    target_link_libraries(${driver} PRIVATE Qt6::Widgets)
    target_compile_features(${driver} PRIVATE cxx_std_20)
    target_compile_options(${driver} PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    target_include_directories(${driver} PRIVATE ../Modules/Interface)
    set_property(TARGET ${driver} PROPERTY FOLDER "View/Tests")
    set(extra_args)
    if(driver STREQUAL "RealClientView" OR driver STREQUAL "EngineeringView" OR driver STREQUAL "ReaNativeView")
        list(APPEND extra_args --exe "${test_codex_exe}")
    endif()
    add_test(NAME ${name} COMMAND ${test_python} "${CMAKE_CURRENT_SOURCE_DIR}/${script}"
        --agent "$<TARGET_FILE:AgentAppTestHost>" --driver "$<TARGET_FILE:${driver}>"
        --peer "$<TARGET_FILE:AgentExecutionProtocolHost>"
        --scratch "${CMAKE_CURRENT_BINARY_DIR}/${driver}/$<CONFIG>" ${extra_args})
    set_tests_properties(${name} PROPERTIES TIMEOUT ${timeout} ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endfunction()

function(add_native_test name script timeout)
    add_test(NAME ${name} COMMAND ${test_python} "${CMAKE_CURRENT_SOURCE_DIR}/${script}"
        --exe "${test_codex_exe}" --scratch "${CMAKE_CURRENT_BINARY_DIR}/${name}/$<CONFIG>" ${ARGN})
    set_tests_properties(${name} PROPERTIES TIMEOUT ${timeout} LABELS "integration;native")
endfunction()

add_native_test(Agent.Execution.NativeHistoryContract CheckNativeHistoryContract.py 120)
add_native_test(Agent.Execution.NativeAppServer NativeAppServerTests.py 180)
foreach(check IN ITEMS Board Goals Hooks)
    string(TOLOWER "${check}" scenario)
    add_native_test(Agent.Execution.Native${check} NativeAppServerTests.py 180 --case "${scenario}")
    set_tests_properties(Agent.Execution.Native${check} PROPERTIES RESOURCE_LOCK agent_restart PROCESSORS 2)
endforeach()
add_desktop_test(Agent.Desktop.Project ProjectView CheckProject.py 90)
set(AGENTAPP_TEST_MAPPED_PARENT "" CACHE STRING "Existing Windows mapped parent for the project test")
if(NOT AGENTAPP_TEST_MAPPED_PARENT STREQUAL "")
    if(NOT WIN32 OR NOT IS_ABSOLUTE "${AGENTAPP_TEST_MAPPED_PARENT}")
        message(FATAL_ERROR "AGENTAPP_TEST_MAPPED_PARENT requires an absolute Windows mapped directory")
    endif()
    add_test(NAME Agent.Desktop.MappedProject COMMAND ${test_python}
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckProject.py" --agent "$<TARGET_FILE:AgentAppTestHost>"
        --driver "$<TARGET_FILE:ProjectView>" --peer "$<TARGET_FILE:AgentExecutionProtocolHost>"
        --scratch "${CMAKE_CURRENT_BINARY_DIR}/mapped-project/$<CONFIG>"
        --mapped-root "${AGENTAPP_TEST_MAPPED_PARENT}")
    set_tests_properties(Agent.Desktop.MappedProject PROPERTIES TIMEOUT 90 LABELS "integration;mapped-project"
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()
add_desktop_test(Agent.Desktop.ModelSettings ModelSettingsView CheckModelSettings.py 90)
if(WIN32)
    target_link_libraries(ModelSettingsView PRIVATE crypt32)
endif()
add_desktop_test(Agent.Desktop.Session SessionView CheckSession.py 120)
if(WIN32)
    # The full session suite launches fresh hosts with independent package checks.
    # Keep the per-launch deadline enforced by DesktopFixture.
    set_property(TEST Agent.Desktop.Session PROPERTY TIMEOUT 300)
endif()
add_desktop_test(Agent.Desktop.UiReplay UiReplayView UiReplay.py 180)
add_desktop_test(Agent.Desktop.PerformanceReplay PerformanceView PerformanceReplay.py 120)
if(WIN32)
    target_link_libraries(PerformanceView PRIVATE psapi)
endif()
add_desktop_test(Agent.Desktop.RealClient RealClientView CheckRealClient.py 180)
add_desktop_test(Agent.Execution.NativeEngineering EngineeringView CheckEngineering.py 180)
add_desktop_test(Agent.Execution.NativeRea ReaNativeView CheckNativeRea.py 250)
set_tests_properties(Agent.Execution.NativeEngineering Agent.Execution.NativeRea PROPERTIES
    LABELS "integration;native;local-rea" RESOURCE_LOCK "agent_restart;rea" PROCESSORS 2)
get_target_property(adapter_build CodexAdapterModule BINARY_DIR)
add_test(NAME Agent.Tools.EngineeringSkills COMMAND ${test_python}
    "${CMAKE_CURRENT_SOURCE_DIR}/CheckEngineeringSkills.py" --app "$<TARGET_FILE:AgentApp>"
    --stamp "${adapter_build}/skills/$<CONFIG>/AgentSkillsManifest.h"
    --scratch "${CMAKE_CURRENT_BINARY_DIR}/skills/$<CONFIG>" $<$<TARGET_EXISTS:AgentAppEngineeringTools>:--require-tools>
    COMMAND_EXPAND_LISTS)
set_tests_properties(Agent.Tools.EngineeringSkills PROPERTIES
    FIXTURES_SETUP agent_engineering_skills LABELS "integration;engineering" TIMEOUT 60)
if(WIN32)
    # Full backend tree verification gets 120 s, with the original 30 s for the other checks.
    set_property(TEST Agent.Tools.EngineeringSkills PROPERTY TIMEOUT 150)
    add_test(NAME Agent.Tests.WindowsReleaseContract COMMAND ${test_python}
        "${CMAKE_CURRENT_SOURCE_DIR}/WindowsReleaseTests.py")
    set_tests_properties(Agent.Tests.WindowsReleaseContract PROPERTIES TIMEOUT 30)
endif()
set_property(TEST Agent.Execution.NativeEngineering APPEND PROPERTY FIXTURES_REQUIRED agent_engineering_skills)
if(WIN32 AND TARGET AgentAppEngineeringTools)
    set(package_args)
    if(AGENTAPP_ENGINEERING_PACKAGES)
        list(APPEND package_args --packages "${AGENTAPP_ENGINEERING_PACKAGES}")
    endif()
    add_test(NAME Agent.Tests.EngineeringDeployment COMMAND ${test_python}
        "${CMAKE_CURRENT_SOURCE_DIR}/EngineeringDeploymentTests.py" --app "$<TARGET_FILE:AgentApp>"
        --stamp "${CMAKE_BINARY_DIR}/Launcher/engineering/$<CONFIG>/installed.json" ${package_args}
        --scratch "${CMAKE_CURRENT_BINARY_DIR}/engineering-deployment/$<CONFIG>")
    set_tests_properties(Agent.Tests.EngineeringDeployment PROPERTIES
        LABELS "integration;engineering" RESOURCE_LOCK engineering PROCESSORS 2 TIMEOUT 300)
    foreach(suite IN ITEMS DotNetCpp AssetWeb)
        add_test(NAME Agent.Tools.${suite} COMMAND ${test_python}
            "${CMAKE_CURRENT_SOURCE_DIR}/../Tools/Toolchains/${suite}Smoke.py"
            --tools "$<TARGET_FILE_DIR:AgentApp>/EngineeringTools")
        set_tests_properties(Agent.Tools.${suite} PROPERTIES
            FIXTURES_REQUIRED agent_engineering_skills LABELS "integration;engineering"
            RESOURCE_LOCK engineering PROCESSORS 2 TIMEOUT 240)
    endforeach()
    # DotNetCpp checks 90 tool invocations, including two independent C++ generators.
    # Each invocation retains its separate 90-second deadline.
    set_property(TEST Agent.Tools.DotNetCpp PROPERTY TIMEOUT 360)
endif()
# Three sequential host launches in CheckRea.py, plus setup and diagnostics.
math(EXPR rea_timeout "110 + 110 + (64 * 5 + 80) + 30")
add_desktop_test(Agent.Tools.Rea ReaView CheckRea.py ${rea_timeout})
add_fixture(ReaMissingView ReaMissingView.cpp ReaView ZReaMissingView)
target_link_libraries(ReaMissingView PRIVATE Qt6::Core)
target_include_directories(ReaMissingView PRIVATE ../Modules/Interface)
target_compile_features(ReaMissingView PRIVATE cxx_std_20)
add_dependencies(ReaView ReaMissingView)
add_test(NAME Agent.Tools.ReaCollections COMMAND ${test_python} "${CMAKE_CURRENT_SOURCE_DIR}/CheckReaCollections.py"
    --agent "$<TARGET_FILE:AgentAppTestHost>" --driver "$<TARGET_FILE:ReaView>"
    --peer "$<TARGET_FILE:AgentExecutionProtocolHost>"
    --scratch "${CMAKE_CURRENT_BINARY_DIR}/rea-collections/$<CONFIG>")
add_test(NAME Agent.Tools.ReaManaged COMMAND ${test_python} "${CMAKE_CURRENT_SOURCE_DIR}/CheckReaManaged.py"
    --agent "$<TARGET_FILE:AgentAppTestHost>" --driver "$<TARGET_FILE:ReaView>"
    --peer "$<TARGET_FILE:AgentExecutionProtocolHost>"
    --scratch "${CMAKE_CURRENT_BINARY_DIR}/rea-managed/$<CONFIG>")
# Collections observes the 30-second idle expiry of two live native sessions.
set_tests_properties(Agent.Tools.ReaCollections PROPERTIES TIMEOUT 215 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
set_tests_properties(Agent.Tools.ReaManaged PROPERTIES TIMEOUT 180 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
set_tests_properties(Agent.Tools.Rea Agent.Tools.ReaCollections Agent.Tools.ReaManaged
    PROPERTIES LABELS "integration;local-rea" RESOURCE_LOCK rea PROCESSORS 2)
if(WIN32)
    set_property(TEST Agent.Tools.ReaManaged APPEND PROPERTY FIXTURES_REQUIRED agent_engineering_skills)
    find_package(Qt6 REQUIRED COMPONENTS Concurrent)
    add_executable(AgentReaProofTests ReaProofTests.cpp)
    target_compile_features(AgentReaProofTests PRIVATE cxx_std_20)
    target_link_libraries(AgentReaProofTests PRIVATE Qt6::Core Qt6::Concurrent)
    target_compile_definitions(AgentReaProofTests PRIVATE NOMINMAX)
    target_compile_options(AgentReaProofTests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    set_target_properties(AgentReaProofTests PROPERTIES FOLDER "Module/Tests"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
    add_custom_command(TARGET AgentReaProofTests POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_FILE:Qt6::Core>" "$<TARGET_FILE:Qt6::Concurrent>"
                "$<TARGET_FILE_DIR:AgentReaProofTests>"
        VERBATIM)
    add_test(NAME Agent.Tools.ReaProof COMMAND "$<TARGET_FILE:AgentReaProofTests>"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../runtime/rea"
        "${CMAKE_CURRENT_BINARY_DIR}/ReaProof/$<CONFIG>")
    set_tests_properties(Agent.Tools.ReaProof PROPERTIES
        LABELS "integration;local-rea" RESOURCE_LOCK rea TIMEOUT 60)
    add_native_test(Agent.Execution.McpIdentity CheckMcpIdentity.py 150)
    set_tests_properties(Agent.Execution.McpIdentity PROPERTIES LABELS "integration;native;local-rea"
        RESOURCE_LOCK "agent_restart;rea" PROCESSORS 2)
    add_test(NAME Agent.Tools.ReaService COMMAND ${test_python}
        "${CMAKE_CURRENT_SOURCE_DIR}/../Tools/REA/Service/check.py"
        --app "$<TARGET_FILE:AgentApp>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/ReaService/$<CONFIG>")
    set_tests_properties(Agent.Tools.ReaService PROPERTIES
        LABELS "integration;local-rea" RESOURCE_LOCK rea RUN_SERIAL TRUE PROCESSORS 2 TIMEOUT 240)
    add_test(NAME Agent.Tools.ReaCapacity COMMAND ${test_python}
        "${CMAKE_CURRENT_SOURCE_DIR}/../Tools/Skills/tests/CheckReaCapacity.py"
        --app "$<TARGET_FILE:AgentApp>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/ReaCapacity/$<CONFIG>")
    set_tests_properties(Agent.Tools.ReaCapacity PROPERTIES
        LABELS "integration;engineering;local-rea" RESOURCE_LOCK rea PROCESSORS 2 TIMEOUT 120)
    foreach(suite IN ITEMS ReaEvidence ReaBatch Web25 Assets25 Platforms25 ChromiumDeployment)
        add_test(NAME Agent.Tools.${suite} COMMAND ${test_python} "${CMAKE_CURRENT_SOURCE_DIR}/Check${suite}.py"
            --app "$<TARGET_FILE:AgentApp>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/${suite}/$<CONFIG>")
        set_tests_properties(Agent.Tools.${suite} PROPERTIES
            FIXTURES_REQUIRED agent_engineering_skills LABELS "integration;engineering;local-rea"
            RESOURCE_LOCK rea PROCESSORS 2 TIMEOUT 180)
    endforeach()
    # The native operation admits 480 s. Its harness allows 540 s, plus
    # compilation of the fixture and verification of the retained evidence.
    set_property(TEST Agent.Tools.ReaBatch PROPERTY TIMEOUT 600)
    # The Web suite also runs several independent offline Chromium checks.
    # Keep the 90 s per-invocation guard in CheckWeb25.py.
    set_property(TEST Agent.Tools.Web25 PROPERTY TIMEOUT 420)
endif()
set_tests_properties(Agent.Desktop.RealClient Agent.Execution.NativeAppServer
    PROPERTIES LABELS "integration;native" PROCESSORS 2)
set_tests_properties(Agent.Execution.NativeHistoryContract Agent.Execution.NativeAppServer Agent.Desktop.RealClient
    PROPERTIES RESOURCE_LOCK agent_restart)

set(AGENTAPP_TEST_MAC_BUNDLE "" CACHE STRING "Absolute path to the separately built Release AgentApp.app")
set(AGENTAPP_TEST_CODEX_ALTERNATE "" CACHE STRING "Absolute path to a second same-commit Release codex-runtime")
foreach(path_option IN ITEMS AGENTAPP_TEST_MAC_BUNDLE AGENTAPP_TEST_CODEX_ALTERNATE)
    if(NOT "${${path_option}}" STREQUAL "" AND NOT IS_ABSOLUTE "${${path_option}}")
        message(FATAL_ERROR "${path_option} requires an absolute path")
    endif()
endforeach()
set(alternate_runtime_args)
if(NOT "${AGENTAPP_TEST_CODEX_ALTERNATE}" STREQUAL "")
    list(APPEND alternate_runtime_args --alternate "${AGENTAPP_TEST_CODEX_ALTERNATE}")
elseif(WIN32)
    message(STATUS "Windows Release acceptance requires AGENTAPP_TEST_CODEX_ALTERNATE (Setup.ps1 -TestCodexAlternate).")
endif()
# CTest automatically includes a required fixture even for a single -R selection.
# Single-config builds also need the check when ctest is invoked without -C.
string(TOUPPER "${CMAKE_BUILD_TYPE}" test_build_type)
if(CMAKE_CONFIGURATION_TYPES OR test_build_type STREQUAL "RELEASE")
    if(CMAKE_CONFIGURATION_TYPES)
        set(release_only CONFIGURATIONS Release)
    endif()
    add_test(NAME Agent.Tests.ReleaseRuntime COMMAND "${AGENTAPP_CODEX_PYTHON}" -I -B
        "${CMAKE_CURRENT_SOURCE_DIR}/../Tools/Codex/deploy.py"
        --app "$<TARGET_FILE:AgentApp>" --config Release --verify ${AGENTAPP_CODEX_VERIFY_ARGS} ${release_only})
    set_tests_properties(Agent.Tests.ReleaseRuntime PROPERTIES FIXTURES_SETUP agent_release_runtime TIMEOUT 60)
    add_test(NAME Agent.Tests.ReleaseHost COMMAND "${AGENTAPP_CODEX_PYTHON}" -I -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckReleaseHost.py"
        --app "$<TARGET_FILE:AgentApp>" ${alternate_runtime_args} ${AGENTAPP_CODEX_VERIFY_ARGS} ${release_only})
    set_tests_properties(Agent.Tests.ReleaseHost PROPERTIES FIXTURES_REQUIRED agent_release_runtime TIMEOUT 180)
    if(APPLE AND NOT "${AGENTAPP_TEST_MAC_BUNDLE}" STREQUAL "")
        add_test(NAME Agent.Tests.ReleaseBundle COMMAND "${AGENTAPP_CODEX_PYTHON}" -I -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckReleaseHost.py" --bundle
            --app "${AGENTAPP_TEST_MAC_BUNDLE}/Contents/MacOS/AgentApp"
            ${alternate_runtime_args} ${AGENTAPP_CODEX_VERIFY_ARGS} ${release_only})
        set_tests_properties(Agent.Tests.ReleaseBundle PROPERTIES FIXTURES_REQUIRED agent_release_runtime TIMEOUT 360)
    endif()
    get_property(registered_tests DIRECTORY PROPERTY TESTS)
    foreach(name IN LISTS registered_tests)
        if(name MATCHES "^Agent[.](Execution[.](Native|McpIdentity)|Desktop[.]|Plugins[.]|Tools[.](Rea(Collections|Managed|Evidence|Batch|Capacity|Service|Proof)?|Web25|Assets25|Platforms25|ChromiumDeployment)$|Execution[.]ProfileExit$)")
            set_property(TEST "${name}" APPEND PROPERTY FIXTURES_REQUIRED "$<$<CONFIG:Release>:agent_release_runtime>")
        endif()
    endforeach()
endif()
# Every desktop fixture selects its own isolated data and substitute (if any).
# Do not inherit a substitute in packaged-runtime tests.
get_property(agent_fixture_tests DIRECTORY PROPERTY TESTS)
foreach(name IN LISTS agent_fixture_tests)
    if(NOT name STREQUAL "Agent.Tests.ReleaseRuntime")
        set_property(TEST "${name}" APPEND PROPERTY ENVIRONMENT
            "AGENTAPP_DATA_DIR=" "AGENTAPP_CODEX_EXE=" "AGENTAPP_REA_ROOT="
            "AGENT_PROTOCOL_PYTHON=" "AGENT_PROTOCOL_SCRIPT=")
    endif()
endforeach()
