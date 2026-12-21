# Only reserve resources the fixture actually uses. APPEND preserves integration
# labels and the existing model lock for optional live tests.
function(agent_test_lock resource)
    foreach(name IN LISTS ARGN)
        if(TEST "${name}")
            set_property(TEST "${name}" APPEND PROPERTY RESOURCE_LOCK "agent_${resource}")
            set_property(TEST "${name}" APPEND PROPERTY LABELS "resource-${resource}")
        endif()
    endforeach()
endfunction()

# The namespace, project protocol and direct workflow suites run multiple real
# Go/CMake builds. CTest accounts for the extra processes within the caller's -j budget.
function(agent_test_weight category)
    foreach(name IN LISTS ARGN)
        if(TEST "${name}")
            set_property(TEST "${name}" PROPERTY PROCESSORS 2)
            set_property(TEST "${name}" APPEND PROPERTY LABELS "resource-${category}")
        endif()
    endforeach()
endfunction()

if(AGENTAPP_TEST_LINUX_ISOLATION OR APPLE)
    if(APPLE)
        agent_test_lock(isolation Agent.Tools.IsolationContracts)
    elseif(WIN32)
        agent_test_lock(isolation Agent.Tools.InterruptedBuild)
    endif()
    # VerificationOnly gains AGENT_VERIFY_GO and ProjectProtocol gains
    # AGENT_VERIFY_ISOLATED_EXEC only in this configuration. DirectResume stops
    # after readback. OutputRouting rejects invalid export requests before exec.
    agent_test_lock(isolation
        Agent.Tools.ProjectCommand Agent.Tools.ExportCommand
        Agent.Execution.TicketNamespace Agent.Execution.ProjectProtocol
        Agent.Execution.ManagedCommand Agent.Collaboration.BuiltDeliveryInputs
        Agent.Workflow.Direct Agent.Workflow.debug Agent.Workflow.spec
        Agent.Workflow.VerificationOnly Agent.Workflow.VerificationTicket
        Agent.Workflow.Acceptance.edits Agent.Workflow.Acceptance.tests)
    agent_test_weight(cpu Agent.Execution.TicketNamespace Agent.Execution.ProjectProtocol Agent.Workflow.Direct)
endif()
if(WIN32 OR APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # The platform page starts AgentPlatformProbe even in the default build.
    # These live checks also use TicketSandboxFixture.guest_command directly.
    agent_test_lock(isolation Agent.Desktop.ProjectRequirements
        Agent.Desktop.LiveTicketRestart Agent.Desktop.LiveGoEditor)
endif()

agent_test_lock(rea Agent.Tools.ReaOfficial Agent.Tools.ReaRuntime
    Agent.Tools.ReaDispatch Agent.Desktop.ReaPreviewRuntime)
agent_test_weight(cpu Agent.Tools.ReaOfficial Agent.Tools.ReaRuntime)

# Output and review recovery start 15 and 17 desktop hosts. The optional
# native recovery matrix starts 22 independent relay and app-server pairs.
# Step recovery also launches a fresh app-server for each case and cold resume.
# ProvisionalRecovery adds a warm and cold queued-input check to its shared batch.
agent_test_lock(restart Agent.Execution.MissingRolloutRecovery
    Agent.Commands.ApprovalWorkingDirectory Agent.Collaboration.QueuedDispatchRecovery
    Agent.Collaboration.CorruptRecovery Agent.Execution.DetachedSpecConflict
    Agent.Collaboration.OutputLimitRecovery Agent.Collaboration.ReviewRecovery
    Agent.Collaboration.DispatchDelivery
    Agent.Context.NativeToolRecovery Agent.Context.NativeStepRecovery Agent.Context.NativeContinuation)

# Keep a second slot free of competing work during 20,000 receipt writes,
# projections and cleanup. Other tests still run beside it at -j3 and -j5.
agent_test_weight(disk Agent.Context.ReceiptHistory Agent.Context.BudgetScale Agent.Context.TaskHistory)
if(APPLE)
    # ProfileExit starts a new process for each uncertain and retired writer.
    agent_test_lock(restart Agent.Context.TaskHistory Agent.Execution.ProfileExit)
endif()
