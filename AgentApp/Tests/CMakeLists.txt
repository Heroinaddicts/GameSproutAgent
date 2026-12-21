set(plugin_test_dir "${CMAKE_CURRENT_BINARY_DIR}/plugins/$<CONFIG>")
find_package(Qt6 REQUIRED COMPONENTS Widgets)
find_package(Python3 3.9 COMPONENTS Interpreter QUIET)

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

add_executable(AgentProjectReadTests ProjectReadToolsTests.cpp ../Modules/ToolRunModule/ProjectReadTools.cpp
    TicketFileToolsTests.cpp ../Modules/ToolRunModule/TicketFileTools.cpp)
target_include_directories(AgentProjectReadTests PRIVATE ../Modules/ToolRunModule)
target_compile_features(AgentProjectReadTests PRIVATE cxx_std_20)
target_link_libraries(AgentProjectReadTests PRIVATE Qt6::Core AgentApp::LauncherApi)
if(MSVC)
    target_compile_options(AgentProjectReadTests PRIVATE /utf-8)
endif()
set_target_properties(AgentProjectReadTests PROPERTIES FOLDER "Module/Tests" RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
add_test(NAME Agent.Tools.ProjectRead COMMAND AgentProjectReadTests)

add_executable(AgentSkillSpanTests SkillSpanTests.cpp ../Views/SessionUI/SkillSuggestions.cpp)
target_compile_features(AgentSkillSpanTests PRIVATE cxx_std_20)
target_link_libraries(AgentSkillSpanTests PRIVATE AgentApp::LauncherApi Qt6::Widgets)
target_include_directories(AgentSkillSpanTests PRIVATE ../Views/SessionUI ../Modules/Interface)
set_target_properties(AgentSkillSpanTests PROPERTIES FOLDER "Module/Tests" RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
add_test(NAME Agent.Desktop.SkillSpans COMMAND AgentSkillSpanTests)
set_tests_properties(Agent.Desktop.SkillSpans PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 15)

add_executable(AgentTaskIntentTests TaskIntentTests.cpp)
target_link_libraries(AgentTaskIntentTests PRIVATE Qt6::Core)
target_include_directories(AgentTaskIntentTests PRIVATE ../Modules/Shared)
target_compile_options(AgentTaskIntentTests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
set_target_properties(AgentTaskIntentTests PROPERTIES FOLDER "Module/Tests" RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
add_test(NAME Agent.Workflow.TaskIntent COMMAND AgentTaskIntentTests)
add_executable(AgentCommandScratchTests CommandScratchTests.cpp)
target_link_libraries(AgentCommandScratchTests PRIVATE Qt6::Core)
target_compile_features(AgentCommandScratchTests PRIVATE cxx_std_20)
target_include_directories(AgentCommandScratchTests PRIVATE ../Modules/Shared)
target_compile_options(AgentCommandScratchTests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
set_target_properties(AgentCommandScratchTests PROPERTIES FOLDER "Module/Tests" RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
add_test(NAME Agent.Tools.CommandScratch COMMAND AgentCommandScratchTests)
set_tests_properties(Agent.Tools.CommandScratch PROPERTIES TIMEOUT 60)
foreach(check IN ITEMS WorkflowRules WorkflowProof)
    add_executable(Agent${check}Tests ${check}Test.cpp)
    target_link_libraries(Agent${check}Tests PRIVATE Qt6::Core AgentApp::LauncherApi)
    target_include_directories(Agent${check}Tests PRIVATE ../Modules/Shared)
    target_compile_options(Agent${check}Tests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    set_target_properties(Agent${check}Tests PROPERTIES FOLDER "Module/Tests" RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
    add_test(NAME Agent.Collaboration.${check} COMMAND Agent${check}Tests)
endforeach()

find_package(Qt6 REQUIRED COMPONENTS Concurrent)
add_library(AgentWriteFixture OBJECT
    ../Modules/ToolRunModule/ToolRunModule.cpp ../Modules/ToolRunModule/ProjectReadTools.cpp
    ../Modules/ToolRunModule/TicketFileTools.cpp ../Modules/ToolRunModule/IsolatedCommand.cpp
    ../Modules/ToolRunModule/isolated.qrc)
set_target_properties(AgentWriteFixture PROPERTIES AUTORCC ON FOLDER "Module/Tests")
target_compile_features(AgentWriteFixture PUBLIC cxx_std_20)
target_compile_options(AgentWriteFixture PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
target_include_directories(AgentWriteFixture PUBLIC ../Modules/ToolRunModule)
target_compile_definitions(AgentWriteFixture PUBLIC AGENT_TEST_TICKET_WRITES)
target_link_libraries(AgentWriteFixture PUBLIC Qt6::Core Qt6::Concurrent AgentApp::LauncherApi)
add_executable(AgentTicketWriteTests TicketWriteTests.cpp)
target_link_libraries(AgentTicketWriteTests PRIVATE AgentWriteFixture)
add_executable(AgentHistoryRecoveryTests AgentHistoryRecoveryTests.cpp
    ../Modules/AgentRunModule/AgentHistoryStore.cpp)
target_include_directories(AgentHistoryRecoveryTests PRIVATE ../Modules/AgentRunModule)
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
foreach(driver IN ITEMS AgentTicketWriteTests AgentHistoryRecoveryTests AgentCodexTransportTests AgentCodexExecutableTests)
    target_compile_features(${driver} PRIVATE cxx_std_20)
    target_link_libraries(${driver} PRIVATE Qt6::Core AgentApp::LauncherApi)
    target_compile_options(${driver} PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    set_target_properties(${driver} PROPERTIES FOLDER "Module/Tests" RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
endforeach()
add_test(NAME Agent.Tools.WriteRecovery COMMAND AgentTicketWriteTests)
option(AGENTAPP_TEST_LINUX_ISOLATION "Exercise the installed Linux or WSL isolation backend" OFF)
if(AGENTAPP_TEST_LINUX_ISOLATION OR APPLE)
    if(APPLE)
        add_dependencies(AgentTicketWriteTests AgentIsolationHost)
        add_test(NAME Agent.Tools.IsolationContracts COMMAND AgentTicketWriteTests --isolation-contracts)
        set_tests_properties(Agent.Tools.IsolationContracts PROPERTIES TIMEOUT 360 LABELS "integration;local-isolation"
            ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1")
    elseif(WIN32)
        add_test(NAME Agent.Tools.InterruptedBuild COMMAND AgentTicketWriteTests --interrupted-build)
        set_tests_properties(Agent.Tools.InterruptedBuild PROPERTIES TIMEOUT 180 LABELS "integration;local-isolation"
            ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1")
    endif()
    add_test(NAME Agent.Tools.ProjectCommand COMMAND AgentTicketWriteTests --project-command)
    set_tests_properties(Agent.Tools.ProjectCommand PROPERTIES TIMEOUT 180 LABELS "integration;local-isolation"
        ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1")
    add_test(NAME Agent.Tools.ExportCommand COMMAND AgentTicketWriteTests --export-command)
    set_tests_properties(Agent.Tools.ExportCommand PROPERTIES TIMEOUT 240 LABELS "integration;local-isolation"
        ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1")
endif()
add_test(NAME Agent.Execution.HistoryRecovery COMMAND AgentHistoryRecoveryTests)
set_tests_properties(Agent.Tools.WriteRecovery Agent.Execution.HistoryRecovery PROPERTIES TIMEOUT 60)

add_fixture(AgentApprovalStateView ApprovalStateView.cpp approval-state-driver ZApprovalStateView)
target_sources(AgentApprovalStateView PRIVATE ../Modules/CodexAdapterModule/NativeApproval.cpp)
target_include_directories(AgentApprovalStateView PRIVATE ../Modules/CodexAdapterModule)
target_link_libraries(AgentApprovalStateView PRIVATE Qt6::Core Qt6::Widgets)
set_property(TARGET AgentApprovalStateView PROPERTY FOLDER "View/Tests")
if(MSVC)
    target_compile_options(AgentApprovalStateView PRIVATE /utf-8)
endif()
add_test(NAME Agent.Commands.ApprovalState COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
    "-Ddriver=$<TARGET_FILE:AgentApprovalStateView>" "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/approval-state/$<CONFIG>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckApprovalState.cmake")
set_tests_properties(Agent.Commands.ApprovalState PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 120)

add_fixture(AgentBudgetView AgentBudgetView.cpp agent-budget-driver ZAgentBudgetView)
target_link_libraries(AgentBudgetView PRIVATE Qt6::Widgets)
set_property(TARGET AgentBudgetView PROPERTY FOLDER "View/Tests")
add_test(NAME Agent.Context.AgentBudgets COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
    "-Ddriver=$<TARGET_FILE:AgentBudgetView>" "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/agent-budgets/$<CONFIG>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckAgentBudgets.cmake")
set_tests_properties(Agent.Context.AgentBudgets PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 90)

add_fixture(AgentApprovalModeView ApprovalModeView.cpp approval-mode-driver ZApprovalModeView)
target_link_libraries(AgentApprovalModeView PRIVATE Qt6::Widgets)
set_property(TARGET AgentApprovalModeView PROPERTY FOLDER "View/Tests")
add_test(NAME Agent.Desktop.ApprovalModes COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
    "-Ddriver=$<TARGET_FILE:AgentApprovalModeView>" "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/approval-modes/$<CONFIG>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckApprovalModes.cmake")
if(WIN32 AND NOT "$ENV{QT_QPA_PLATFORM}" STREQUAL "offscreen")
    # The Windows platform plugin also renders the menu's real system fonts for the screenshot.
    set(approval_qpa windows)
else()
    set(approval_qpa offscreen)
endif()
set_tests_properties(Agent.Desktop.ApprovalModes PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${approval_qpa}" TIMEOUT 120)

add_fixture(AgentCommandOutcomeAdapter CommandOutcomeAdapter.cpp outcome-adapter CodexAdapterModule)
add_fixture(AgentCommandOutcomeView CommandOutcomeView.cpp outcome-view ZCommandOutcomeView)
target_link_libraries(AgentCommandOutcomeAdapter PRIVATE Qt6::Core)
target_link_libraries(AgentCommandOutcomeView PRIVATE Qt6::Widgets)
set_property(TARGET AgentCommandOutcomeAdapter PROPERTY FOLDER "Module/Tests")
set_property(TARGET AgentCommandOutcomeView PROPERTY FOLDER "View/Tests")
if(MSVC)
    target_compile_options(AgentCommandOutcomeView PRIVATE /utf-8)
endif()
add_test(NAME Agent.Desktop.CommandOutcomes COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
    "-Dadapter=$<TARGET_FILE:AgentCommandOutcomeAdapter>" "-Ddriver=$<TARGET_FILE:AgentCommandOutcomeView>"
    "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/command-outcomes/$<CONFIG>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckCommandOutcomes.cmake")
set_tests_properties(Agent.Desktop.CommandOutcomes PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 150)

add_fixture(AgentTaskStateView AgentTaskStateView.cpp task-state-driver ZAgentTaskStateView)
target_link_libraries(AgentTaskStateView PRIVATE Qt6::Core)
set_property(TARGET AgentTaskStateView PROPERTY FOLDER "View/Tests")
if(MSVC)
    target_compile_options(AgentTaskStateView PRIVATE /utf-8)
endif()
add_test(NAME Agent.Tasks.Lifecycle COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
    "-Ddriver=$<TARGET_FILE:AgentTaskStateView>" "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/task-state/$<CONFIG>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckAgentTaskState.cmake")
set_tests_properties(Agent.Tasks.Lifecycle PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 150)
add_test(NAME Agent.Tasks.CorruptRecovery COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
    "-Ddriver=$<TARGET_FILE:AgentTaskStateView>" "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/task-recovery/$<CONFIG>"
    -Ddamaged=ON -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckAgentTaskState.cmake")
set_tests_properties(Agent.Tasks.CorruptRecovery PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 180)

function(add_collaboration_fixture target source test_name script)
    add_fixture(${target} ${source} ${target} Z${target})
    target_link_libraries(${target} PRIVATE Qt6::Widgets)
    set_property(TARGET ${target} PROPERTY FOLDER "View/Tests")
    if(MSVC)
        target_compile_options(${target} PRIVATE /utf-8)
    endif()
    add_test(NAME ${test_name} COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
        "-Dpython=${Python3_EXECUTABLE}"
        "-Ddriver=$<TARGET_FILE:${target}>" "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/${target}/$<CONFIG>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/${script}")
    set_tests_properties(${test_name} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 150)
endfunction()

add_collaboration_fixture(AgentChangeSetView ChangeSetView.cpp Agent.Changes.Snapshots CheckChangeSets.cmake)
add_collaboration_fixture(AgentExecutionRecoveryView ExecutionRecoveryView.cpp Agent.Execution.ProjectRecovery CheckExecutionRecovery.cmake)
add_collaboration_fixture(AgentCollaborationStateView CollaborationStateView.cpp Agent.Collaboration.State CheckCollaborationState.cmake)
add_collaboration_fixture(AgentIntegrationAcceptanceView IntegrationAcceptanceView.cpp Agent.Collaboration.IntegrationAcceptance CheckIntegrationAcceptance.cmake)
add_test(NAME Agent.Collaboration.MissingRoot COMMAND "${CMAKE_COMMAND}"
    "-Dagent=$<TARGET_FILE:AgentAppTestHost>" "-Ddriver=$<TARGET_FILE:AgentIntegrationAcceptanceView>"
    "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/missing-root/$<CONFIG>" -Dmissing_root=ON
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckIntegrationAcceptance.cmake")
set_tests_properties(Agent.Collaboration.MissingRoot PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 240)
foreach(mode IN ITEMS alias preparing)
    add_test(NAME Agent.Collaboration.MissingRoot.${mode} COMMAND "${CMAKE_COMMAND}"
        "-Dagent=$<TARGET_FILE:AgentAppTestHost>" "-Ddriver=$<TARGET_FILE:AgentIntegrationAcceptanceView>"
        "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/missing-root-${mode}/$<CONFIG>" "-Dmissing_root=${mode}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckIntegrationAcceptance.cmake")
    set_tests_properties(Agent.Collaboration.MissingRoot.${mode} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 240)
endforeach()
add_test(NAME Agent.Collaboration.AcceptanceBranches COMMAND "${CMAKE_COMMAND}"
    "-Dagent=$<TARGET_FILE:AgentAppTestHost>" "-Ddriver=$<TARGET_FILE:AgentIntegrationAcceptanceView>"
    "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/branches/$<CONFIG>" -Dbranches=ON
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckIntegrationAcceptance.cmake")
foreach(scope IN ITEMS origin project unknown conflict conflict-version)
    add_test(NAME Agent.Collaboration.DamagedSource.${scope} COMMAND "${CMAKE_COMMAND}"
        "-Dagent=$<TARGET_FILE:AgentAppTestHost>" "-Ddriver=$<TARGET_FILE:AgentIntegrationAcceptanceView>"
        "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/damage-${scope}/$<CONFIG>" "-Ddamage=${scope}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckIntegrationAcceptance.cmake")
    set_tests_properties(Agent.Collaboration.DamagedSource.${scope} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 100)
endforeach()
set_tests_properties(Agent.Collaboration.AcceptanceBranches PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 150)
add_collaboration_fixture(AgentCollaborationViewTest CollaborationViewTest.cpp Agent.Desktop.Collaboration CheckCollaborationUI.cmake)
set_tests_properties(Agent.Desktop.Collaboration PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${approval_qpa}")
add_fixture(AgentDispatchAdapter DispatchAdapter.cpp dispatch-adapter CodexAdapterModule)
add_fixture(AgentAutomaticDispatchView AutomaticDispatchView.cpp dispatch-driver ZAutomaticDispatchView)
target_link_libraries(AgentDispatchAdapter PRIVATE Qt6::Core)
target_link_libraries(AgentAutomaticDispatchView PRIVATE Qt6::Widgets)
set_property(TARGET AgentDispatchAdapter PROPERTY FOLDER "Module/Tests")
set_property(TARGET AgentAutomaticDispatchView PROPERTY FOLDER "View/Tests")
if(MSVC)
    target_compile_options(AgentAutomaticDispatchView PRIVATE /utf-8)
endif()
add_test(NAME Agent.Collaboration.AutomaticDispatch COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
    "-Dadapter=$<TARGET_FILE:AgentDispatchAdapter>" "-Ddriver=$<TARGET_FILE:AgentAutomaticDispatchView>"
    "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/dispatch/$<CONFIG>" -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckAutomaticDispatch.cmake")
set_tests_properties(Agent.Collaboration.AutomaticDispatch PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 300)
add_fixture(AgentReplyDocumentsView ReplyDocumentsView.cpp reply-documents-driver ZReplyDocumentsView)
target_link_libraries(AgentReplyDocumentsView PRIVATE Qt6::Widgets)
target_compile_options(AgentReplyDocumentsView PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
set_target_properties(AgentReplyDocumentsView PROPERTIES AUTOMOC ON FOLDER "View/Tests")
add_test(NAME Agent.Desktop.ReplyDocuments COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
    "-Dadapter=$<TARGET_FILE:AgentDispatchAdapter>" "-Ddriver=$<TARGET_FILE:AgentReplyDocumentsView>"
    "-Dscenario=ReplyDocuments" "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/reply-documents/$<CONFIG>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckAutomaticDispatch.cmake")
set_tests_properties(Agent.Desktop.ReplyDocuments PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 120)
foreach(scenario IN ITEMS GuardianDispatch UpgradeDispatch ProjectMode PeerDispatch DispatchTranscript DispatchResults)
    set(driver Agent${scenario}View)
    add_fixture(${driver} ${scenario}View.cpp ${scenario}-driver Z${scenario}View)
    target_link_libraries(${driver} PRIVATE Qt6::Widgets)
    set_property(TARGET ${driver} PROPERTY FOLDER "View/Tests")
    if(MSVC)
        target_compile_options(${driver} PRIVATE /utf-8)
    endif()
    add_test(NAME Agent.Collaboration.${scenario} COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
        "-Dadapter=$<TARGET_FILE:AgentDispatchAdapter>" "-Ddriver=$<TARGET_FILE:${driver}>" "-Dscenario=${scenario}"
        "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/${scenario}/$<CONFIG>" -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckAutomaticDispatch.cmake")
    set_tests_properties(Agent.Collaboration.${scenario} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 300)
endforeach()
set_tests_properties(Agent.Collaboration.DispatchResults PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${approval_qpa}")
add_collaboration_fixture(AgentProjectSetupView ProjectSetupView.cpp Agent.Desktop.ProjectSetup CheckProjectSetup.cmake)
add_collaboration_fixture(AgentProjectRemovalView ProjectRemovalView.cpp Agent.Desktop.ProjectRemoval CheckProjectRemoval.cmake)
add_collaboration_fixture(AgentModelSettingsView ModelSettingsView.cpp Agent.Desktop.ModelSettings CheckModelSettings.cmake)
if(WIN32)
    target_link_libraries(AgentModelSettingsView PRIVATE Crypt32)
endif()
set_tests_properties(Agent.Desktop.ProjectSetup PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${approval_qpa}")
add_collaboration_fixture(AgentProjectSessionView ProjectSessionView.cpp Agent.Desktop.ProjectSessions CheckProjectSessions.cmake)
set_tests_properties(Agent.Desktop.ProjectSessions PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${approval_qpa};AGENT_ASSIGN_LIVE=0")

add_executable(AgentTaskReceiptTests TaskReceiptTests.cpp ../Modules/CodexAdapterModule/TaskReceipt.cpp)
target_include_directories(AgentTaskReceiptTests PRIVATE ../Modules/CodexAdapterModule)
target_link_libraries(AgentTaskReceiptTests PRIVATE AgentApp::LauncherApi Qt6::Core)
if(MSVC)
    target_compile_options(AgentTaskReceiptTests PRIVATE /utf-8)
endif()
set_target_properties(AgentTaskReceiptTests PROPERTIES FOLDER "Module/Tests" RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
add_test(NAME Agent.Tasks.Receipt COMMAND AgentTaskReceiptTests)

add_executable(AgentDispatchToolScopeTests DispatchToolScopeTests.cpp)
target_include_directories(AgentDispatchToolScopeTests PRIVATE ../Modules/CodexAdapterModule)
target_link_libraries(AgentDispatchToolScopeTests PRIVATE AgentApp::LauncherApi Qt6::Core)
if(MSVC)
    target_compile_options(AgentDispatchToolScopeTests PRIVATE /utf-8)
endif()
set_target_properties(AgentDispatchToolScopeTests PROPERTIES FOLDER "Module/Tests" RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
add_test(NAME Agent.Collaboration.DispatchToolScope COMMAND AgentDispatchToolScopeTests)

add_fixture(AgentStoredTraceView StoredTraceView.cpp stored-trace-driver ZStoredTraceView)
target_link_libraries(AgentStoredTraceView PRIVATE Qt6::Widgets)
if(MSVC)
    target_compile_options(AgentStoredTraceView PRIVATE /utf-8)
endif()
set_property(TARGET AgentStoredTraceView PROPERTY FOLDER "View/Tests")

add_fixture(AgentTraceRoundsView TraceRoundsView.cpp trace-rounds-driver ZTraceRoundsView)
target_link_libraries(AgentTraceRoundsView PRIVATE Qt6::Widgets)
if(MSVC)
    target_compile_options(AgentTraceRoundsView PRIVATE /utf-8)
endif()
set_property(TARGET AgentTraceRoundsView PROPERTY FOLDER "View/Tests")
if(Python3_Interpreter_FOUND)
    set(relay_test_python "${Python3_EXECUTABLE}")
elseif(WIN32)
    # The ARM64 installation can be registered only with the Windows Python launcher.
    find_program(agent_python_launcher NAMES py)
    if(agent_python_launcher)
        set(relay_test_python "${agent_python_launcher}" -3)
    endif()
endif()
set(test_codex_exe "$<TARGET_FILE_DIR:AgentApp>/codex-runtime/codex${CMAKE_EXECUTABLE_SUFFIX}")
set(AGENTAPP_TEST_MAPPED_PARENT "" CACHE STRING "Opt in to SMB project tests under an existing mapped drive directory")
if(NOT AGENTAPP_TEST_MAPPED_PARENT STREQUAL "" AND (NOT WIN32 OR NOT relay_test_python))
    message(FATAL_ERROR "Mapped project tests require Windows and a Python interpreter")
endif()
# Use the launcher's exact interpreter for both deployment checks. The relay's
# optional Windows py launcher can resolve a different Python from PATH.
if(NOT IS_ABSOLUTE "${AGENTAPP_CODEX_PYTHON}")
    message(FATAL_ERROR "Codex deployment tests require the launcher's absolute Python interpreter path.")
endif()
add_test(NAME Agent.Tests.CodexDeployment COMMAND "${AGENTAPP_CODEX_PYTHON}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/CodexDeploymentTests.py" --verifier "$<TARGET_FILE:AgentCodexExecutableTests>")
set_tests_properties(Agent.Tests.CodexDeployment PROPERTIES TIMEOUT 30)
if(relay_test_python)
    if(APPLE)
        add_executable(AgentColdReceiptTests ColdReceiptTests.cpp)
        target_link_libraries(AgentColdReceiptTests PRIVATE AgentWriteFixture)
        set_target_properties(AgentColdReceiptTests PROPERTIES FOLDER "Module/Tests" RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
        add_test(NAME Agent.Tools.ColdReceipts COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckColdReceipts.py" "$<TARGET_FILE:AgentColdReceiptTests>")
        set_tests_properties(Agent.Tools.ColdReceipts PROPERTIES TIMEOUT 90)
    endif()
    add_test(NAME Agent.Tests.HostIsolation COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckHostIsolation.py" "$<TARGET_FILE:AgentApp>" "$<TARGET_FILE:AgentAppTestHost>")
    set_tests_properties(Agent.Tests.HostIsolation PROPERTIES TIMEOUT 15)
    add_test(NAME Agent.Desktop.ModelSettingsConnection COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckModelSettingsConnection.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentModelSettingsView>" "${CMAKE_CURRENT_BINARY_DIR}/model-settings-connection/$<CONFIG>"
        "${CMAKE_COMMAND}")
    set_tests_properties(Agent.Desktop.ModelSettingsConnection PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)
    add_executable(AgentExecutionProtocolHost ExecutionProtocolHost.cpp)
    foreach(mode IN ITEMS serial parallel)
        add_test(NAME Agent.Collaboration.ReviewRestart.${mode} COMMAND "${CMAKE_COMMAND}"
            "-Dagent=$<TARGET_FILE:AgentAppTestHost>" "-Ddriver=$<TARGET_FILE:AgentIntegrationAcceptanceView>"
            "-Dprotocol=$<TARGET_FILE:AgentExecutionProtocolHost>" "-Dpython=${Python3_EXECUTABLE}"
            "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/reviews-${mode}/$<CONFIG>" "-Dreview=${mode}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckIntegrationAcceptance.cmake")
        set_tests_properties(Agent.Collaboration.ReviewRestart.${mode} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 150)
    endforeach()
    add_test(NAME Agent.Execution.NativeHistoryContract COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeHistoryContract.py" --exe
        "${test_codex_exe}"
        --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-history-contract/$<CONFIG>")
    set_tests_properties(Agent.Execution.NativeHistoryContract PROPERTIES TIMEOUT 120)
    add_test(NAME Agent.Collaboration.CorruptRecovery COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckCorruptCollaboration.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>")
    set_tests_properties(Agent.Collaboration.CorruptRecovery PROPERTIES TIMEOUT 120 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    add_fixture(AgentProfileExitWriter ProfileExitWriter.cpp profile-exit AProfileExitWriter)
    target_link_libraries(AgentProfileExitWriter PRIVATE Qt6::Core)
    add_test(NAME Agent.Execution.ProfileExit COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckProfileExit.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentProfileExitWriter>" "${CMAKE_CURRENT_BINARY_DIR}/profile-exit/$<CONFIG>")
    set_tests_properties(Agent.Execution.ProfileExit PROPERTIES TIMEOUT 90)
    add_fixture(AgentUiReplayView UiReplayView.cpp ui-replay ZUiReplayView)
    target_link_libraries(AgentUiReplayView PRIVATE Qt6::Widgets)
    if(MSVC)
        target_compile_options(AgentUiReplayView PRIVATE /utf-8)
    endif()
    set_property(TARGET AgentUiReplayView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Desktop.UiReplay COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckUiReplay.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentUiReplayView>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        5000 "${CMAKE_CURRENT_BINARY_DIR}/ui-replay-evidence/$<CONFIG>")
    set_tests_properties(Agent.Desktop.UiReplay PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)
    set_target_properties(AgentExecutionProtocolHost PROPERTIES FOLDER "Module/Tests")
    add_fixture(AgentSessionModelRoutingView SessionModelRoutingView.cpp session-model-routing-driver ZSessionModelRoutingView)
    target_link_libraries(AgentSessionModelRoutingView PRIVATE Qt6::Widgets)
    if(MSVC)
        target_compile_options(AgentSessionModelRoutingView PRIVATE /utf-8)
    endif()
    set_property(TARGET AgentSessionModelRoutingView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Desktop.SessionModelRouting COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckSessionModelRouting.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentSessionModelRoutingView>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/session-model-routing/$<CONFIG>")
    set_tests_properties(Agent.Desktop.SessionModelRouting PROPERTIES TIMEOUT 120)
    foreach(scenario IN ITEMS same switch restart active)
        add_test(NAME Agent.Desktop.SessionModelFailure.${scenario} COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckSessionModelRouting.py" "$<TARGET_FILE:AgentAppTestHost>"
            "$<TARGET_FILE:AgentSessionModelRoutingView>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
            "${CMAKE_CURRENT_BINARY_DIR}/session-model-failure/$<CONFIG>" "${scenario}")
        set_tests_properties(Agent.Desktop.SessionModelFailure.${scenario} PROPERTIES TIMEOUT 120)
    endforeach()
    add_fixture(AgentNativeMemoryIsolationView NativeMemoryIsolationView.cpp memory-isolation-driver ZNativeMemoryIsolationView)
    target_link_libraries(AgentNativeMemoryIsolationView PRIVATE Qt6::Widgets)
    if(MSVC)
        target_compile_options(AgentNativeMemoryIsolationView PRIVATE /utf-8)
    endif()
    set_property(TARGET AgentNativeMemoryIsolationView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Context.BudgetScale COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckBudgetScale.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentBudgetView>" "${CMAKE_CURRENT_BINARY_DIR}/budget-scale/$<CONFIG>")
    set_tests_properties(Agent.Context.BudgetScale PROPERTIES TIMEOUT 300)
    add_fixture(AgentProjectRequirementsView ProjectRequirementsView.cpp requirements-driver ZProjectRequirementsView)
    target_link_libraries(AgentProjectRequirementsView PRIVATE Qt6::Widgets)
    target_compile_options(AgentProjectRequirementsView PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    set_property(TARGET AgentProjectRequirementsView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Desktop.ProjectRequirements COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckProjectRequirements.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentProjectRequirementsView>" "$<TARGET_FILE:AgentDispatchAdapter>"
        "${CMAKE_CURRENT_BINARY_DIR}/requirements/$<CONFIG>")
    set_tests_properties(Agent.Desktop.ProjectRequirements PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 210)
    add_test(NAME Agent.Desktop.StoredReplay COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/CheckStoredReplay.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentStoredTraceView>" "$<TARGET_FILE:AgentDispatchAdapter>"
        "${CMAKE_CURRENT_BINARY_DIR}/stored-replay/$<CONFIG>")
    add_test(NAME Agent.Desktop.PaymentFailureReplay COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/CheckStoredReplay.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentStoredTraceView>" "$<TARGET_FILE:AgentDispatchAdapter>"
        "${CMAKE_CURRENT_BINARY_DIR}/stored-replay/$<CONFIG>" --payment)
    set_tests_properties(Agent.Desktop.StoredReplay PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${approval_qpa}" TIMEOUT 150)
    set_tests_properties(Agent.Desktop.PaymentFailureReplay PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 150)
    foreach(mode IN ITEMS Offline Runtime)
        add_test(NAME Agent.Desktop.ReaPreview${mode} COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckStoredReplay.py" "$<TARGET_FILE:AgentAppTestHost>"
            "$<TARGET_FILE:AgentStoredTraceView>" "$<TARGET_FILE:AgentDispatchAdapter>"
            "${CMAKE_CURRENT_BINARY_DIR}/rea-preview/$<CONFIG>" --rea-preview ${mode})
        set_tests_properties(Agent.Desktop.ReaPreview${mode} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 90)
    endforeach()
    set_tests_properties(Agent.Desktop.ReaPreviewRuntime PROPERTIES SKIP_RETURN_CODE 77 LABELS "integration;local-rea")
    add_test(NAME Agent.Desktop.TraceRoundsProtocol COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
        "-Ddriver=$<TARGET_FILE:AgentTraceRoundsView>" "-Dprotocol=$<TARGET_FILE:AgentExecutionProtocolHost>"
        "-Dpython=${Python3_EXECUTABLE}" "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/trace-protocol/$<CONFIG>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckTraceRounds.cmake")
    set_tests_properties(Agent.Desktop.TraceRoundsProtocol PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${approval_qpa}" TIMEOUT 120)
    add_fixture(AgentProjectExecutionProtocolView ProjectExecutionProtocolView.cpp execution-protocol-driver ZProjectExecutionProtocolView)
    target_link_libraries(AgentProjectExecutionProtocolView PRIVATE Qt6::Widgets)
    set_property(TARGET AgentProjectExecutionProtocolView PROPERTY FOLDER "View/Tests")
    set(project_protocol_command ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckProjectExecutionProtocol.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentProjectExecutionProtocolView>" "$<TARGET_FILE:AgentExecutionProtocolHost>")
    foreach(removed IN ITEMS selected literal)
        add_test(NAME Agent.Execution.SkillSlot.${removed} COMMAND ${project_protocol_command}
            "${CMAKE_CURRENT_BINARY_DIR}/skill-slot-${removed}/$<CONFIG>")
        set_tests_properties(Agent.Execution.SkillSlot.${removed} PROPERTIES TIMEOUT 210
            ENVIRONMENT "AGENT_DIRECT_WORKFLOW=acceptance;AGENT_MISSING_FACT=slot;AGENT_REMOVE_GUIDE=${removed}")
    endforeach()
    add_test(NAME Agent.Workflow.InterruptedVerification COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/interrupted-verification/$<CONFIG>")
    set_tests_properties(Agent.Workflow.InterruptedVerification PROPERTIES TIMEOUT 180
        ENVIRONMENT "AGENT_DIRECT_WORKFLOW=acceptance;AGENT_MISSING_FACT=interruption")
    add_test(NAME Agent.Workflow.InterruptLiveVerification COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/interrupt-live-verification/$<CONFIG>")
    set_tests_properties(Agent.Workflow.InterruptLiveVerification PROPERTIES TIMEOUT 180
        ENVIRONMENT "AGENT_DIRECT_WORKFLOW=acceptance;AGENT_MISSING_FACT=interruption-live")
    add_test(NAME Agent.Workflow.MixedQuestion COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/mixed-question/$<CONFIG>")
    set_tests_properties(Agent.Workflow.MixedQuestion PROPERTIES TIMEOUT 90
        ENVIRONMENT "AGENT_DIRECT_WORKFLOW=mixed-question")
    add_test(NAME Agent.Workflow.VerificationReference COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/verify-reference/$<CONFIG>")
    set_tests_properties(Agent.Workflow.VerificationReference PROPERTIES TIMEOUT 180
        ENVIRONMENT "AGENT_DIRECT_WORKFLOW=verify;AGENT_VERIFY_REFERENCE=1")
    add_test(NAME Agent.Workflow.RestrictedContinuation COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/restricted-continuation/$<CONFIG>")
    set_tests_properties(Agent.Workflow.RestrictedContinuation PROPERTIES TIMEOUT 180
        ENVIRONMENT "AGENT_DIRECT_WORKFLOW=read-only;AGENT_READ_RESTRICTED=1")
    add_test(NAME Agent.Workflow.ReadOnlyContinuation COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/read-only-continuation/$<CONFIG>")
    set_tests_properties(Agent.Workflow.ReadOnlyContinuation PROPERTIES TIMEOUT 180
        ENVIRONMENT "AGENT_DIRECT_WORKFLOW=read-only")
    add_test(NAME Agent.Workflow.VerificationOnly COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/verification-only/$<CONFIG>")
    set_tests_properties(Agent.Workflow.VerificationOnly PROPERTIES TIMEOUT 180
        ENVIRONMENT "AGENT_DIRECT_WORKFLOW=verify")
    add_test(NAME Agent.Execution.NativeSkillsQueue COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/native-runtime/$<CONFIG>")
    set_tests_properties(Agent.Execution.NativeSkillsQueue PROPERTIES TIMEOUT 120
        ENVIRONMENT "AGENT_PROTOCOL_CASE=native-skills")
    foreach(mutation IN ITEMS disable delete replace)
        add_test(NAME Agent.Execution.NativeSkillsQueue.${mutation} COMMAND ${project_protocol_command}
            "${CMAKE_CURRENT_BINARY_DIR}/native-skills-${mutation}/$<CONFIG>")
        set_tests_properties(Agent.Execution.NativeSkillsQueue.${mutation} PROPERTIES TIMEOUT 120
            ENVIRONMENT "AGENT_PROTOCOL_CASE=native-skills;AGENT_SKILL_MUTATION=${mutation}")
    endforeach()
    add_test(NAME Agent.Execution.NativeHistoryPages COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/native-history-pages/$<CONFIG>")
    set_tests_properties(Agent.Execution.NativeHistoryPages PROPERTIES TIMEOUT 120
        ENVIRONMENT "AGENT_PROTOCOL_CASE=history-pages")
    foreach(variant IN ITEMS older conflict changed-head)
        add_test(NAME Agent.Execution.NativeHistoryPages.${variant} COMMAND ${project_protocol_command}
            "${CMAKE_CURRENT_BINARY_DIR}/native-history-${variant}/$<CONFIG>")
        set_tests_properties(Agent.Execution.NativeHistoryPages.${variant} PROPERTIES TIMEOUT 120
            ENVIRONMENT "AGENT_PROTOCOL_CASE=history-pages;AGENT_HISTORY_VARIANT=${variant}")
    endforeach()
    add_test(NAME Agent.Execution.ProjectProtocol COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/project-execution-protocol/$<CONFIG>")
    set_tests_properties(Agent.Execution.ProjectProtocol PROPERTIES TIMEOUT 120)
    add_test(NAME Agent.Execution.CoordinatorPublication COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/coordinator-publication/$<CONFIG>")
    set_tests_properties(Agent.Execution.CoordinatorPublication PROPERTIES TIMEOUT 120
        ENVIRONMENT "AGENT_DIRECT_WORKFLOW=coordinator-output")
    if(NOT AGENTAPP_TEST_MAPPED_PARENT STREQUAL "")
        # Do not canonicalize the selected drive letter into its backing UNC.
        set(mapped_protocol_command ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckMappedRoot.py" "$<TARGET_FILE:AgentAppTestHost>"
            "$<TARGET_FILE:AgentProjectExecutionProtocolView>" "$<TARGET_FILE:AgentExecutionProtocolHost>")
        add_test(NAME Agent.Execution.MappedRoot COMMAND ${mapped_protocol_command}
            "${CMAKE_CURRENT_BINARY_DIR}/mapped-root/$<CONFIG>" --mapped-parent "${AGENTAPP_TEST_MAPPED_PARENT}")
        add_test(NAME Agent.Execution.MappedAdditionalIdentity COMMAND ${mapped_protocol_command}
            "${CMAKE_CURRENT_BINARY_DIR}/mapped-extra/$<CONFIG>" --mapped-parent "${AGENTAPP_TEST_MAPPED_PARENT}" --extra-identity)
        foreach(view IN ITEMS Setup Session)
            set(script "CheckProjectSetup.cmake")
            if(view STREQUAL "Session")
                set(script "CheckProjectSessions.cmake")
            endif()
            add_test(NAME Agent.Desktop.MappedProject${view} COMMAND ${relay_test_python} -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/MappedProjectFixture.py" "${AGENTAPP_TEST_MAPPED_PARENT}"
                "${CMAKE_CURRENT_BINARY_DIR}/mapped-${view}/$<CONFIG>" "${CMAKE_COMMAND}"
                "${CMAKE_CURRENT_SOURCE_DIR}/${script}" "$<TARGET_FILE:AgentAppTestHost>"
                "$<TARGET_FILE:AgentProject${view}View>")
        endforeach()
        set_tests_properties(Agent.Execution.MappedRoot Agent.Execution.MappedAdditionalIdentity Agent.Desktop.MappedProjectSetup
            Agent.Desktop.MappedProjectSession PROPERTIES LABELS mapped-project TIMEOUT 180)
    endif()
    add_test(NAME Agent.Workflow.RequirementContext COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/requirement-context/$<CONFIG>")
    set_tests_properties(Agent.Workflow.RequirementContext PROPERTIES TIMEOUT 120
        ENVIRONMENT "AGENT_DIRECT_WORKFLOW=requirements")
    add_test(NAME Agent.Workflow.RequirementDispatch COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/requirement-dispatch/$<CONFIG>")
    set_tests_properties(Agent.Workflow.RequirementDispatch PROPERTIES TIMEOUT 120
        ENVIRONMENT "AGENT_PROTOCOL_CASE=requirement-dispatch")
    add_test(NAME Agent.Workflow.RequirementRecovery COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/requirement-recovery/$<CONFIG>")
    set_tests_properties(Agent.Workflow.RequirementRecovery PROPERTIES TIMEOUT 180
        ENVIRONMENT "AGENT_PROTOCOL_CASE=requirement-recovery")
    add_test(NAME Agent.Execution.AdditionalDirectories COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/project-directories/$<CONFIG>")
    set_tests_properties(Agent.Execution.AdditionalDirectories PROPERTIES TIMEOUT 110
        ENVIRONMENT "AGENT_DIRECT_WORKFLOW=additional-directories")
    add_test(NAME Agent.Tools.ReaOffline COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/rea-offline/$<CONFIG>")
    set_tests_properties(Agent.Tools.ReaOffline PROPERTIES TIMEOUT 120 ENVIRONMENT "AGENT_DIRECT_WORKFLOW=rea")
    add_test(NAME Agent.Tools.ReaRuntime COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/rea-runtime/$<CONFIG>")
    set_tests_properties(Agent.Tools.ReaRuntime PROPERTIES TIMEOUT 120 ENVIRONMENT "AGENT_DIRECT_WORKFLOW=rea-runtime"
        SKIP_RETURN_CODE 77 LABELS "integration;local-rea")
    add_test(NAME Agent.Tools.ReaOfficial COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/rea-official/$<CONFIG>")
    set_tests_properties(Agent.Tools.ReaOfficial PROPERTIES TIMEOUT 300
        ENVIRONMENT "AGENT_DIRECT_WORKFLOW=rea-runtime;AGENT_REA_OFFICIAL=1"
        SKIP_RETURN_CODE 77 LABELS "integration;local-rea")
    add_test(NAME Agent.Tools.ReaDispatch COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/rea-dispatch/$<CONFIG>")
    set_tests_properties(Agent.Tools.ReaDispatch PROPERTIES TIMEOUT 120 ENVIRONMENT "AGENT_PROTOCOL_CASE=rea-dispatch"
        SKIP_RETURN_CODE 77 LABELS "integration;local-rea")
    foreach(provider IN ITEMS strata remote stored-remote stored-env-interference)
        add_test(NAME Agent.Execution.ProjectProtocol.${provider} COMMAND ${project_protocol_command}
            "${CMAKE_CURRENT_BINARY_DIR}/project-execution-protocol/${provider}/$<CONFIG>" "${provider}")
        set_tests_properties(Agent.Execution.ProjectProtocol.${provider} PROPERTIES TIMEOUT 120)
    endforeach()
    add_test(NAME Agent.Execution.NativeReview COMMAND ${project_protocol_command}
        "${CMAKE_CURRENT_BINARY_DIR}/native-review/$<CONFIG>")
    set_tests_properties(Agent.Execution.NativeReview PROPERTIES ENVIRONMENT "AGENT_PROTOCOL_CASE=native-review" TIMEOUT 120)
    add_fixture(AgentRecoveryInterleaveView RecoveryInterleaveView.cpp recovery-interleave-driver ZRecoveryInterleaveView)
    target_link_libraries(AgentRecoveryInterleaveView PRIVATE Qt6::Widgets)
    set_property(TARGET AgentRecoveryInterleaveView PROPERTY FOLDER "View/Tests")
    add_fixture(AgentPreparedDispatchView PreparedDispatchView.cpp prepared-dispatch-driver ZPreparedDispatchView)
    target_link_libraries(AgentPreparedDispatchView PRIVATE Qt6::Core)
    set_property(TARGET AgentPreparedDispatchView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Collaboration.PreparedDispatch COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckPreparedDispatch.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "$<TARGET_FILE:AgentPreparedDispatchView>" "${CMAKE_CURRENT_BINARY_DIR}/prepared-dispatch/$<CONFIG>")
    set_tests_properties(Agent.Collaboration.PreparedDispatch PROPERTIES TIMEOUT 180)
    add_test(NAME Agent.Execution.RecoveryFixture COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/RecoveryFixtureTests.py")
    add_test(NAME Agent.Execution.RecoveryInterleaving COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckRecoveryInterleaving.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "$<TARGET_FILE:AgentRecoveryInterleaveView>" "${CMAKE_CURRENT_BINARY_DIR}/recovery-interleave/$<CONFIG>")
    set_tests_properties(Agent.Execution.RecoveryInterleaving PROPERTIES TIMEOUT 90)
    add_test(NAME Agent.Collaboration.QueuedDispatchRecovery COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckQueuedDispatchRecovery.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/queued-dispatch/$<CONFIG>")
    set_tests_properties(Agent.Collaboration.QueuedDispatchRecovery PROPERTIES TIMEOUT 90)
    add_test(NAME Agent.Execution.ProvisionalRecovery COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckProvisionalRecovery.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/provisional-recovery/$<CONFIG>" "$<TARGET_FILE:AgentRecoveryInterleaveView>")
    set_tests_properties(Agent.Execution.ProvisionalRecovery PROPERTIES TIMEOUT 90)
    add_test(NAME Agent.Collaboration.AdmissionCrash COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckQueuedDispatchRecovery.py" --admission-crash
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/admission-crash/$<CONFIG>")
    set_tests_properties(Agent.Collaboration.AdmissionCrash PROPERTIES TIMEOUT 90)
    add_test(NAME Agent.Collaboration.FirstOpenRecovery COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckQueuedDispatchRecovery.py" --first-open
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/first-open-recovery/$<CONFIG>")
    set_tests_properties(Agent.Collaboration.FirstOpenRecovery PROPERTIES TIMEOUT 180)
    add_test(NAME Agent.Execution.MissingRolloutRecovery COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckMissingRolloutRecovery.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/missing-rollout/$<CONFIG>")
    set_tests_properties(Agent.Execution.MissingRolloutRecovery PROPERTIES TIMEOUT 120)
    add_fixture(AgentDetachedDraftView DetachedDraftView.cpp detached-draft-driver ZDetachedDraftView)
    target_link_libraries(AgentDetachedDraftView PRIVATE Qt6::Widgets)
    set_property(TARGET AgentDetachedDraftView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Execution.DetachedSpecConflict COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckDetachedSpecConflict.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/detached-spec-conflict/$<CONFIG>" "$<TARGET_FILE:AgentDetachedDraftView>")
    set_tests_properties(Agent.Execution.DetachedSpecConflict PROPERTIES TIMEOUT 90)
    add_fixture(AgentRecoveryPagingView RecoveryPagingView.cpp recovery-paging-driver ZRecoveryPagingView)
    target_link_libraries(AgentRecoveryPagingView PRIVATE Qt6::Widgets)
    set_property(TARGET AgentRecoveryPagingView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Execution.RecoveryPaging COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckRecoveryPaging.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/recovery-paging/$<CONFIG>" "$<TARGET_FILE:AgentRecoveryPagingView>")
    set_tests_properties(Agent.Execution.RecoveryPaging PROPERTIES TIMEOUT 90)
    add_test(NAME Agent.Collaboration.DeliveryInputs COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckDeliveryInputs.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/delivery-inputs/$<CONFIG>")
    set_tests_properties(Agent.Collaboration.DeliveryInputs PROPERTIES TIMEOUT 120)
    set(ticket_integrity_command ${relay_test_python} -B "${CMAKE_CURRENT_SOURCE_DIR}/CheckTicketIntegrity.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/ticket-integrity/$<CONFIG>" "$<TARGET_FILE:AgentProjectExecutionProtocolView>")
    add_test(NAME Agent.Collaboration.TicketHistory COMMAND ${ticket_integrity_command} explicit bound)
    set_tests_properties(Agent.Collaboration.TicketHistory PROPERTIES TIMEOUT 180)
    if(WIN32)
        add_test(NAME Agent.Tools.LockedFileRecovery COMMAND ${ticket_integrity_command} write)
        set_tests_properties(Agent.Tools.LockedFileRecovery PROPERTIES TIMEOUT 180)
    endif()
    # Use the paired runtime even when no system CLI was present at configure time.
    add_test(NAME Agent.Context.NativeMemoryIsolation COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeMemoryIsolation.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentNativeMemoryIsolationView>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-memory/$<CONFIG>")
    set_tests_properties(Agent.Context.NativeMemoryIsolation PROPERTIES TIMEOUT 120)
    add_test(NAME Agent.Context.NativeBudgetWindows COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeBudgetWindows.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentNativeMemoryIsolationView>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-windows/$<CONFIG>")
    set_tests_properties(Agent.Context.NativeBudgetWindows PROPERTIES TIMEOUT 120)
    # The native delivery round trip needs the product adapter and a dedicated view.
    add_fixture(AgentDispatchDeliveryView DispatchDeliveryView.cpp dispatch-delivery-driver ZDispatchDeliveryView)
    target_link_libraries(AgentDispatchDeliveryView PRIVATE Qt6::Core)
    target_compile_options(AgentDispatchDeliveryView PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    set_property(TARGET AgentDispatchDeliveryView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Collaboration.DispatchDelivery COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckDispatchDelivery.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentDispatchDeliveryView>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/dispatch-delivery/$<CONFIG>")
    set_tests_properties(Agent.Collaboration.DispatchDelivery PROPERTIES TIMEOUT 180)
    add_test(NAME Agent.Context.NativeTurnFailure COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeTurnFailure.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentNativeMemoryIsolationView>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-turn-failure/$<CONFIG>")
    set_tests_properties(Agent.Context.NativeTurnFailure PROPERTIES TIMEOUT 150)
    add_test(NAME Agent.Context.NativeArgumentRecovery COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeArgumentRecovery.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentNativeMemoryIsolationView>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-arguments/$<CONFIG>")
    set_tests_properties(Agent.Context.NativeArgumentRecovery PROPERTIES TIMEOUT 60)
    if(APPLE)
        add_fixture(AgentTaskHistoryView TaskHistoryView.cpp task-history ZTaskHistoryView)
        target_link_libraries(AgentTaskHistoryView PRIVATE Qt6::Widgets)
        add_test(NAME Agent.Context.TaskHistory COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckTaskHistory.py" "$<TARGET_FILE:AgentAppTestHost>"
            "$<TARGET_FILE:AgentTaskHistoryView>" "${test_codex_exe}"
            "${CMAKE_CURRENT_BINARY_DIR}/task-history/$<CONFIG>")
        set_tests_properties(Agent.Context.TaskHistory PROPERTIES TIMEOUT 540)
    endif()
    add_test(NAME Agent.Context.NativeContinuation COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeContinuation.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentNativeMemoryIsolationView>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-continuation/$<CONFIG>")
    set_tests_properties(Agent.Context.NativeContinuation PROPERTIES TIMEOUT 150)
    if(NOT AGENTAPP_TEST_MAPPED_PARENT STREQUAL "")
        add_test(NAME Agent.Context.NativeMappedRoot COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeMappedRoot.py" "$<TARGET_FILE:AgentAppTestHost>"
            "$<TARGET_FILE:AgentNativeMemoryIsolationView>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-mapped/$<CONFIG>"
            --mapped-root "${AGENTAPP_TEST_MAPPED_PARENT}")
        set_tests_properties(Agent.Context.NativeMappedRoot PROPERTIES LABELS mapped-project TIMEOUT 120)
    endif()
    add_test(NAME Agent.Context.NativeHostRecovery COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeMemoryIsolation.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentNativeMemoryIsolationView>" --exercise-tools
        --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-host/$<CONFIG>")
    set_tests_properties(Agent.Context.NativeHostRecovery PROPERTIES TIMEOUT 120)
    add_test(NAME Agent.Context.NativeOutputBatch COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeOutputBatch.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentNativeMemoryIsolationView>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-output-batch/$<CONFIG>")
    set_tests_properties(Agent.Context.NativeOutputBatch PROPERTIES TIMEOUT 150)
    add_test(NAME Agent.Context.NativeChinesePages COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeOutputBatch.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentNativeMemoryIsolationView>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-chinese/$<CONFIG>"
        --chinese-pages)
    set_tests_properties(Agent.Context.NativeChinesePages PROPERTIES TIMEOUT 60)
    if(APPLE)
        add_test(NAME Agent.Execution.NativeMacCommand COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeWindowsCommand.py" "$<TARGET_FILE:AgentAppTestHost>"
            "$<TARGET_FILE:AgentNativeMemoryIsolationView>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-command/$<CONFIG>")
        set_tests_properties(Agent.Execution.NativeMacCommand PROPERTIES TIMEOUT 150)
    elseif(WIN32)
        add_test(NAME Agent.Execution.NativeWindowsCommand COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeWindowsCommand.py" "$<TARGET_FILE:AgentAppTestHost>"
            "$<TARGET_FILE:AgentNativeMemoryIsolationView>" --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-command/$<CONFIG>")
        set_tests_properties(Agent.Execution.NativeWindowsCommand PROPERTIES TIMEOUT 150)
        # Windows waits at least 10 + 5 + 10 seconds for launch A, poll A and launch B.
        # Keep competing CTest workloads off the machine while both commands run concurrently.
        set(native_batch_command ${relay_test_python} -B "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeCommandBatch.py"
            "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentNativeMemoryIsolationView>")
        add_test(NAME Agent.Execution.NativeCommandBatch COMMAND ${native_batch_command}
            --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-command-batch/$<CONFIG>")
        set_tests_properties(Agent.Execution.NativeCommandBatch PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
        if(AGENTAPP_TEST_MAPPED_PARENT)
            add_test(NAME Agent.Execution.NativeCommandBatchMapped COMMAND ${native_batch_command}
                --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-command-mapped/$<CONFIG>"
                --mapped-parent "${AGENTAPP_TEST_MAPPED_PARENT}")
            set_tests_properties(Agent.Execution.NativeCommandBatchMapped PROPERTIES LABELS mapped-project RUN_SERIAL TRUE TIMEOUT 60)
        endif()
    endif()
    add_test(NAME Agent.Context.NativeToolRecovery COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeToolRecovery.py"
        --exe "${test_codex_exe}"
        --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-recovery/$<CONFIG>")
    set_tests_properties(Agent.Context.NativeToolRecovery PROPERTIES TIMEOUT 120)
    add_test(NAME Agent.Context.NativeOverflow COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeContextOverflow.py" --exe "${test_codex_exe}"
        --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-overflow/$<CONFIG>")
    set_tests_properties(Agent.Context.NativeOverflow PROPERTIES TIMEOUT 120)
    if(WIN32)
        add_test(NAME Agent.Context.NativeStepRecovery COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckNativeStepRecovery.py" --exe "${test_codex_exe}"
            --host "$<TARGET_FILE:AgentExecutionProtocolHost>"
            --scratch "${CMAKE_CURRENT_BINARY_DIR}/native-step-recovery/$<CONFIG>")
        set_tests_properties(Agent.Context.NativeStepRecovery PROPERTIES TIMEOUT 120)
    endif()
    add_test(NAME Agent.Collaboration.OutputLimitRecovery COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckOutputLimitRecovery.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/output-limit-recovery/$<CONFIG>")
    set_tests_properties(Agent.Collaboration.OutputLimitRecovery PROPERTIES TIMEOUT 300)
    add_test(NAME Agent.Collaboration.ReviewRecovery COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckOutputLimitRecovery.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/review-recovery/$<CONFIG>" --review-recovery)
    set_tests_properties(Agent.Collaboration.ReviewRecovery PROPERTIES TIMEOUT 300)
    add_test(NAME Agent.Collaboration.PaymentRecovery COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckOutputLimitRecovery.py"
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/payment-recovery/$<CONFIG>" payment payment-review)
    set_tests_properties(Agent.Collaboration.PaymentRecovery PROPERTIES TIMEOUT 300)
    add_test(NAME Agent.Commands.ApprovalWorkingDirectory COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckQueuedDispatchRecovery.py" --approval-cwd
        "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
        "${CMAKE_CURRENT_BINARY_DIR}/approval-working-directory/$<CONFIG>")
    set_tests_properties(Agent.Commands.ApprovalWorkingDirectory PROPERTIES TIMEOUT 90)
    add_test(NAME Agent.Context.BudgetRelay COMMAND ${relay_test_python}
        "${CMAKE_CURRENT_SOURCE_DIR}/BudgetRelayTests.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/../Modules/ContextBudgetModule/budget_guard.py")
    set_tests_properties(Agent.Context.BudgetRelay PROPERTIES TIMEOUT 45)
    foreach(scenario IN ITEMS core budget failures)
        add_test(NAME Agent.Context.OptionalRemoteCount.${scenario} COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/OptionalRemoteCountTests.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/../Modules/ContextBudgetModule/budget_guard.py"
            "${CMAKE_CURRENT_BINARY_DIR}/optional-remote-count/$<CONFIG>" "${scenario}")
        set_tests_properties(Agent.Context.OptionalRemoteCount.${scenario} PROPERTIES TIMEOUT 90)
    endforeach()
    foreach(scenario IN ITEMS core boundaries)
        add_test(NAME Agent.Context.DeepSeekFineCount.${scenario} COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/DeepSeekFineCountTests.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/../Modules/ContextBudgetModule/budget_guard.py"
            "${CMAKE_CURRENT_BINARY_DIR}/deepseek-fine-count/$<CONFIG>" "${scenario}")
        set_tests_properties(Agent.Context.DeepSeekFineCount.${scenario} PROPERTIES TIMEOUT 60)
    endforeach()
    add_fixture(AgentModelSettingsRelayView ModelSettingsRelayView.cpp model-settings-relay-driver ZModelSettingsRelayView)
    target_link_libraries(AgentModelSettingsRelayView PRIVATE Qt6::Core)
    set_property(TARGET AgentModelSettingsRelayView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Context.ModelSettingsRelay COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckModelSettingsRelay.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentModelSettingsRelayView>" "${CMAKE_CURRENT_BINARY_DIR}/model-settings-relay/$<CONFIG>")
    set_tests_properties(Agent.Context.ModelSettingsRelay PROPERTIES TIMEOUT 90)
    add_test(NAME Agent.Context.OptionalRemoteCount.usage COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckOptionalCountUsage.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentModelSettingsRelayView>" "${CMAKE_CURRENT_BINARY_DIR}/optional-remote-count/$<CONFIG>")
    set_tests_properties(Agent.Context.OptionalRemoteCount.usage PROPERTIES TIMEOUT 60)
    add_test(NAME Agent.Context.DeepSeekFineCount.usage COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckOptionalCountUsage.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentModelSettingsRelayView>" "${CMAKE_CURRENT_BINARY_DIR}/deepseek-fine-count/$<CONFIG>" --fine)
    set_tests_properties(Agent.Context.DeepSeekFineCount.usage PROPERTIES TIMEOUT 60)
    add_test(NAME Agent.Context.SessionModelRelay COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckModelSettingsRelay.py" "$<TARGET_FILE:AgentAppTestHost>"
        "$<TARGET_FILE:AgentModelSettingsRelayView>" "${CMAKE_CURRENT_BINARY_DIR}/session-model-relay/$<CONFIG>" --sessions)
    set_tests_properties(Agent.Context.SessionModelRelay PROPERTIES TIMEOUT 90)
    foreach(case IN ITEMS ContextExecutionFacts ContextProjection TaskUsage UsageRecovery RecoveryMemory RecoveryPolicy RecoveryRelay ToolEvidence VerifiedLessons UnknownRecoveryRelay NativeCorrection ToolRejection NativeCommand OutputBatch ReceiptHistory)
        add_test(NAME Agent.Context.${case} COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/${case}Tests.py")
        set_tests_properties(Agent.Context.${case} PROPERTIES TIMEOUT 60)
    endforeach()
    set_tests_properties(Agent.Context.ReceiptHistory PROPERTIES TIMEOUT 240)
    add_test(NAME Agent.Context.TicketWorkState COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/TicketWorkStateTests.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/../Modules/ContextBudgetModule/budget_guard.py")
    set_tests_properties(Agent.Context.TicketWorkState PROPERTIES TIMEOUT 45)
    add_test(NAME Agent.Context.RecoveredRead COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/RecoveredReadTests.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/../Modules/ContextBudgetModule/budget_guard.py"
        "${CMAKE_CURRENT_BINARY_DIR}/recovered-read/$<CONFIG>")
    set_tests_properties(Agent.Context.RecoveredRead PROPERTIES TIMEOUT 60)
    add_test(NAME Agent.Collaboration.CoordinatorOutput COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CoordinatorOutputTests.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/../Modules/ContextBudgetModule/budget_guard.py")
    set_tests_properties(Agent.Collaboration.CoordinatorOutput PROPERTIES TIMEOUT 30)
    add_test(NAME Agent.Context.LocalAdmission COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/LocalAdmissionTests.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/../Modules/ContextBudgetModule/budget_guard.py")
    set_tests_properties(Agent.Context.LocalAdmission PROPERTIES TIMEOUT 30)
    if(AGENTAPP_TEST_LINUX_ISOLATION OR APPLE)
        set_property(TEST Agent.Workflow.VerificationOnly APPEND PROPERTY ENVIRONMENT "AGENT_VERIFY_GO=1")
        foreach(fact IN ITEMS edits tests)
            add_test(NAME Agent.Workflow.Acceptance.${fact} COMMAND ${project_protocol_command}
                "${CMAKE_CURRENT_BINARY_DIR}/acceptance-${fact}/$<CONFIG>")
            set_tests_properties(Agent.Workflow.Acceptance.${fact} PROPERTIES TIMEOUT 180
                ENVIRONMENT "AGENT_DIRECT_WORKFLOW=acceptance;AGENT_MISSING_FACT=${fact}")
        endforeach()
        add_test(NAME Agent.Workflow.VerificationTicket COMMAND ${project_protocol_command}
            "${CMAKE_CURRENT_BINARY_DIR}/verification-ticket/$<CONFIG>")
        set_tests_properties(Agent.Workflow.VerificationTicket PROPERTIES TIMEOUT 120
            ENVIRONMENT "AGENT_PROTOCOL_CASE=verification-ticket;AGENT_VERIFY_GO=1")
        add_test(NAME Agent.Execution.ManagedCommand COMMAND ${project_protocol_command}
            "${CMAKE_CURRENT_BINARY_DIR}/managed-command/$<CONFIG>")
        set_tests_properties(Agent.Execution.ManagedCommand PROPERTIES TIMEOUT 120
            ENVIRONMENT "AGENT_DIRECT_WORKFLOW=managed-command")
        add_test(NAME Agent.Execution.OutputRouting COMMAND ${project_protocol_command}
            "${CMAKE_CURRENT_BINARY_DIR}/output-routing/$<CONFIG>")
        set_tests_properties(Agent.Execution.OutputRouting PROPERTIES TIMEOUT 120)
        add_test(NAME Agent.Workflow.Direct COMMAND ${project_protocol_command}
            "${CMAKE_CURRENT_BINARY_DIR}/workflow-direct/$<CONFIG>")
        set_tests_properties(Agent.Workflow.Direct PROPERTIES TIMEOUT 150
            ENVIRONMENT "AGENT_DIRECT_WORKFLOW=1")
        add_test(NAME Agent.Workflow.DirectResume COMMAND ${project_protocol_command}
            "${CMAKE_CURRENT_BINARY_DIR}/workflow-resume/$<CONFIG>")
        set_tests_properties(Agent.Workflow.DirectResume PROPERTIES TIMEOUT 90
            ENVIRONMENT "AGENT_DIRECT_WORKFLOW=resume")
        foreach(mode IN ITEMS debug spec)
            add_test(NAME Agent.Workflow.${mode} COMMAND ${project_protocol_command}
                "${CMAKE_CURRENT_BINARY_DIR}/workflow-${mode}/$<CONFIG>")
            set_tests_properties(Agent.Workflow.${mode} PROPERTIES TIMEOUT 150
                ENVIRONMENT "AGENT_NATIVE_WORKFLOW=${mode}")
        endforeach()
        add_test(NAME Agent.Collaboration.BuiltDeliveryInputs COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckDeliveryInputs.py"
            "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentExecutionProtocolHost>"
            "${CMAKE_CURRENT_BINARY_DIR}/built-delivery-inputs/$<CONFIG>" --build)
        set_tests_properties(Agent.Collaboration.BuiltDeliveryInputs PROPERTIES TIMEOUT 220)
        if(APPLE)
            set(namespace_host --mac-host "$<TARGET_FILE:AgentIsolationHost>")
        endif()
        add_test(NAME Agent.Execution.TicketNamespace COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckTicketNamespace.py" --scratch "${CMAKE_CURRENT_BINARY_DIR}" ${namespace_host})
        # macOS boots a fresh VM for each command, build and cancellation.
        set_tests_properties(Agent.Execution.TicketNamespace PROPERTIES TIMEOUT 360)
        if(APPLE)
            set_tests_properties(Agent.Execution.TicketNamespace PROPERTIES TIMEOUT 900)
            set_tests_properties(Agent.Execution.ManagedCommand Agent.Workflow.Direct Agent.Workflow.DirectResume
                Agent.Workflow.debug Agent.Workflow.spec PROPERTIES TIMEOUT 360)
        endif()
        set_tests_properties(Agent.Execution.ProjectProtocol PROPERTIES TIMEOUT 360)
        set_property(TEST Agent.Execution.ProjectProtocol APPEND PROPERTY ENVIRONMENT "AGENT_VERIFY_ISOLATED_EXEC=1")
    endif()
endif()

# The optional Basalt checkout supplies a byte tokenizer, a scripted engine, and its HTTP fixture.
set(basalt_runtime "${CMAKE_CURRENT_SOURCE_DIR}/../../runtime/basalt")
if(WIN32)
    set(basalt_python "${basalt_runtime}/py/Scripts/python.exe")
else()
    set(basalt_python "${basalt_runtime}/py/bin/python3")
endif()
if(EXISTS "${basalt_python}" AND EXISTS "${basalt_runtime}/src/serve/tests/test_responses.py")
    add_test(NAME Agent.Context.BasaltResponseCount COMMAND "${basalt_python}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckBasaltResponseCount.py" "${basalt_runtime}/src")
    set_tests_properties(Agent.Context.BasaltResponseCount PROPERTIES TIMEOUT 30)
endif()

# Opt in on a machine with a running local Qwen service and a Codex app-server executable.
option(AGENTAPP_TEST_LIVE_QWEN "Enable the two-process live Qwen desktop acceptance test" OFF)
if(AGENTAPP_TEST_LIVE_QWEN)
    add_collaboration_fixture(AgentLiveGlobalModeView LiveGlobalModeView.cpp Agent.Desktop.LiveGlobalMode CheckLiveGlobalMode.cmake)
    set_tests_properties(Agent.Desktop.LiveGlobalMode PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${approval_qpa}" TIMEOUT 400 LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen)
    add_fixture(AgentLiveTicketRestartView LiveTicketRestartView.cpp ticket-restart-driver ZLiveTicketRestartView)
    target_link_libraries(AgentLiveTicketRestartView PRIVATE Qt6::Widgets)
    set_property(TARGET AgentLiveTicketRestartView PROPERTY FOLDER "View/Tests")
    add_fixture(AgentLiveGoEditorView LiveGoEditorView.cpp go-editor-driver ZLiveGoEditorView)
    target_link_libraries(AgentLiveGoEditorView PRIVATE Qt6::Widgets)
    set_property(TARGET AgentLiveGoEditorView PROPERTY FOLDER "View/Tests")
    if(MSVC)
        target_compile_options(AgentLiveGoEditorView PRIVATE /utf-8)
    endif()
    add_fixture(AgentLiveParcelLabView LiveParcelLabView.cpp parcel-lab-driver ZLiveParcelLabView)
    target_link_libraries(AgentLiveParcelLabView PRIVATE Qt6::Widgets)
    set_property(TARGET AgentLiveParcelLabView PROPERTY FOLDER "View/Tests")
    if(MSVC)
        target_compile_options(AgentLiveParcelLabView PRIVATE /utf-8)
    endif()
    if(relay_test_python)
        if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
            add_test(NAME Agent.Desktop.LiveTicketRestart COMMAND ${relay_test_python} -B
                "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveTicketRestart.py" "$<TARGET_FILE:AgentAppTestHost>"
                "$<TARGET_FILE:AgentLiveTicketRestartView>" "${CMAKE_CURRENT_BINARY_DIR}/ticket-restart/$<CONFIG>")
            set_tests_properties(Agent.Desktop.LiveTicketRestart PROPERTIES
                LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 2200)
        endif()
        add_test(NAME Agent.Desktop.LiveGoEditor COMMAND ${relay_test_python} -B
            "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveGoEditor.py" "$<TARGET_FILE:AgentAppTestHost>"
            "$<TARGET_FILE:AgentLiveGoEditorView>" "${CMAKE_CURRENT_BINARY_DIR}/go-editor/$<CONFIG>")
        set_tests_properties(Agent.Desktop.LiveGoEditor PROPERTIES
            LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 1900)
        foreach(mode IN ITEMS serial parallel)
            add_test(NAME Agent.Desktop.LiveCollaboration.${mode} COMMAND ${relay_test_python}
                "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveCollaboration.py" "$<TARGET_FILE:AgentAppTestHost>"
                "$<TARGET_FILE:AgentLiveParcelLabView>" "${CMAKE_CURRENT_BINARY_DIR}/collaboration-lab/$<CONFIG>" ${mode})
            set_tests_properties(Agent.Desktop.LiveCollaboration.${mode} PROPERTIES
                LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 1900)
        endforeach()
    endif()
    add_test(NAME Agent.Desktop.LiveProjectSessions COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
        "-Ddriver=$<TARGET_FILE:AgentProjectSessionView>" "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/project-sessions-live/$<CONFIG>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckProjectSessions.cmake")
    set_tests_properties(Agent.Desktop.LiveProjectSessions PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${approval_qpa};AGENT_ASSIGN_LIVE=1"
        LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 480)
    add_collaboration_fixture(AgentLiveCollaborationView LiveCollaborationView.cpp Agent.Desktop.LiveCollaboration CheckLiveCollaboration.cmake)
    add_test(NAME Agent.Desktop.LiveProjectDispatch COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>"
        "-Ddriver=$<TARGET_FILE:AgentLiveCollaborationView>" "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/live-project-dispatch/$<CONFIG>"
        "-DprojectLead=ON" -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveCollaboration.cmake")
    set_tests_properties(Agent.Desktop.LiveCollaboration Agent.Desktop.LiveProjectDispatch PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen" LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 650)
    add_fixture(AgentLiveQwenView LiveQwenView.cpp live-driver ZLiveQwenView)
    target_link_libraries(AgentLiveQwenView PRIVATE Qt6::Widgets)
    set_property(TARGET AgentLiveQwenView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Desktop.LiveQwen
        COMMAND "${CMAKE_COMMAND}"
            "-Dagent=$<TARGET_FILE:AgentAppTestHost>" "-Ddriver=$<TARGET_FILE:AgentLiveQwenView>"
            "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/live-qwen/$<CONFIG>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveQwen.cmake")
    # The Windows platform plugin provides the same system fonts as the desktop app.
    if(WIN32)
        set(live_qpa windows)
    else()
        set(live_qpa offscreen)
    endif()
    set_tests_properties(Agent.Desktop.LiveQwen PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${live_qpa}"
        LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 930)
    add_fixture(AgentLiveProjectReadView LiveProjectReadView.cpp read-driver ZLiveProjectReadView)
    target_link_libraries(AgentLiveProjectReadView PRIVATE Qt6::Widgets)
    if(MSVC)
        target_compile_options(AgentLiveProjectReadView PRIVATE /utf-8)
    endif()
    set_property(TARGET AgentLiveProjectReadView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Desktop.LiveProjectRead
        COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>" "-Ddriver=$<TARGET_FILE:AgentLiveProjectReadView>"
            "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/live-project-read/$<CONFIG>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveProjectRead.cmake")
    set_tests_properties(Agent.Desktop.LiveProjectRead PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${live_qpa}"
        LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 930)
    add_fixture(AgentLiveCommandBudgetView LiveCommandBudgetView.cpp command-driver ZLiveCommandBudgetView)
    target_link_libraries(AgentLiveCommandBudgetView PRIVATE Qt6::Widgets)
    if(MSVC)
        target_compile_options(AgentLiveCommandBudgetView PRIVATE /utf-8)
    endif()
    set_property(TARGET AgentLiveCommandBudgetView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Desktop.LiveCommandBudget
        COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>" "-Ddriver=$<TARGET_FILE:AgentLiveCommandBudgetView>"
            "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/live-command-budget/$<CONFIG>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveCommandBudget.cmake")
    set_tests_properties(Agent.Desktop.LiveCommandBudget PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${live_qpa}"
        LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 900)
    add_test(NAME Agent.Desktop.LiveTraceRounds
        COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>" "-Ddriver=$<TARGET_FILE:AgentTraceRoundsView>"
            "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/trace-rounds/$<CONFIG>" -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckTraceRounds.cmake")
    set_tests_properties(Agent.Desktop.LiveTraceRounds PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${live_qpa}" LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 1020)
    add_fixture(AgentLiveDelegationView LiveDelegationView.cpp delegation-driver ZLiveDelegationView)
    target_link_libraries(AgentLiveDelegationView PRIVATE Qt6::Widgets)
    if(MSVC)
        target_compile_options(AgentLiveDelegationView PRIVATE /utf-8)
    endif()
    set_property(TARGET AgentLiveDelegationView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Desktop.LiveDelegation
        COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>" "-Ddriver=$<TARGET_FILE:AgentLiveDelegationView>"
            "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/live-delegation/$<CONFIG>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveDelegation.cmake")
    set_tests_properties(Agent.Desktop.LiveDelegation PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${live_qpa}"
        LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 700)
    if(WIN32)
        add_fixture(AgentLiveNativeBuildView LiveNativeBuildView.cpp native-build-driver ZLiveNativeBuildView)
        target_link_libraries(AgentLiveNativeBuildView PRIVATE Qt6::Widgets)
        if(MSVC)
            target_compile_options(AgentLiveNativeBuildView PRIVATE /utf-8)
        endif()
        set_property(TARGET AgentLiveNativeBuildView PROPERTY FOLDER "View/Tests")
        add_test(NAME Agent.Desktop.LiveNativeBuild
            COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentAppTestHost>" "-Ddriver=$<TARGET_FILE:AgentLiveNativeBuildView>"
                "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/live-native-build/$<CONFIG>"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveNativeBuild.cmake")
        set_tests_properties(Agent.Desktop.LiveNativeBuild PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${live_qpa}"
            LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 600)
        if(relay_test_python)
            add_test(NAME Agent.Desktop.LiveDependencyBuild COMMAND ${relay_test_python}
                "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveDependencyBuild.py"
                "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentLiveNativeBuildView>"
                "${CMAKE_CURRENT_BINARY_DIR}/live-dependency-build/$<CONFIG>")
            set_tests_properties(Agent.Desktop.LiveDependencyBuild PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${live_qpa}"
                LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 600)
            add_fixture(AgentLiveApprovalModeView LiveApprovalModeView.cpp live-mode-driver ZLiveApprovalModeView)
            target_link_libraries(AgentLiveApprovalModeView PRIVATE Qt6::Widgets)
            set_property(TARGET AgentLiveApprovalModeView PROPERTY FOLDER "View/Tests")
            add_test(NAME Agent.Desktop.LiveApprovalModes COMMAND ${relay_test_python}
                "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveApprovalModes.py"
                "$<TARGET_FILE:AgentAppTestHost>" "$<TARGET_FILE:AgentLiveApprovalModeView>"
                "${CMAKE_CURRENT_BINARY_DIR}/live-approval-modes/$<CONFIG>")
            set_tests_properties(Agent.Desktop.LiveApprovalModes PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${live_qpa}"
                LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 240)
        endif()
    endif()
endif()

if(relay_test_python)
    add_test(NAME Agent.Tests.ResourcePolicy COMMAND ${relay_test_python} -B
        "${CMAKE_CURRENT_SOURCE_DIR}/CheckTestResources.py"
        --ctest "${CMAKE_CTEST_COMMAND}" --config=$<CONFIG>
        --registration "${CMAKE_CURRENT_BINARY_DIR}/CTestTestfile.cmake")
endif()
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
        if(name MATCHES "^Agent[.](Execution[.]Native|Context[.]Native|Desktop[.]Live|Collaboration[.]DispatchDelivery$)")
            set_property(TEST "${name}" APPEND PROPERTY FIXTURES_REQUIRED "$<$<CONFIG:Release>:agent_release_runtime>")
        endif()
    endforeach()
endif()
# Every desktop fixture selects its own isolated data and substitute (if any).
# Do not inherit a substitute or a test hook in live and paired-runtime tests.
get_property(agent_fixture_tests DIRECTORY PROPERTY TESTS)
foreach(name IN LISTS agent_fixture_tests)
    if(NOT name STREQUAL "Agent.Tests.ReleaseRuntime")
        set_property(TEST "${name}" APPEND PROPERTY ENVIRONMENT
            "AGENTAPP_DATA_DIR=" "AGENTAPP_CODEX_EXE=" "AGENT_TEST_RELAY_HOOK=" "AGENTAPP_PYTHON="
            "AGENT_PROTOCOL_PROFILE=")
    endif()
endforeach()
include(TestResources.cmake)
