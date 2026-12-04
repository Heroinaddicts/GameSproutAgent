set(plugin_test_dir "${CMAKE_CURRENT_BINARY_DIR}/plugins/$<CONFIG>")
find_package(Qt6 REQUIRED COMPONENTS Widgets)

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

foreach(scenario IN ITEMS Lifecycle Rollback ApiMismatch)
    add_test(NAME Agent.Plugins.${scenario}
        COMMAND "${CMAKE_COMMAND}"
            "-Dagent=$<TARGET_FILE:AgentApp>"
            "-Dfixtures=${plugin_test_dir}"
            "-Dscenario=${scenario}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckPlugins.cmake")
    set_tests_properties(Agent.Plugins.${scenario} PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 90)
endforeach()

add_executable(AgentProjectReadTests ProjectReadToolsTests.cpp ../Modules/ToolRunModule/ProjectReadTools.cpp)
target_include_directories(AgentProjectReadTests PRIVATE ../Modules/ToolRunModule)
target_compile_features(AgentProjectReadTests PRIVATE cxx_std_20)
target_link_libraries(AgentProjectReadTests PRIVATE Qt6::Core)
if(MSVC)
    target_compile_options(AgentProjectReadTests PRIVATE /utf-8)
endif()
set_target_properties(AgentProjectReadTests PROPERTIES FOLDER "Module/Tests" RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
add_test(NAME Agent.Tools.ProjectRead COMMAND AgentProjectReadTests)

# Opt in on a machine with a running local Qwen service and a Codex app-server executable.
option(AGENTAPP_TEST_LIVE_QWEN "Enable the two-process live Qwen desktop acceptance test" OFF)
if(AGENTAPP_TEST_LIVE_QWEN)
    add_fixture(AgentLiveQwenView LiveQwenView.cpp live-driver ZLiveQwenView)
    target_link_libraries(AgentLiveQwenView PRIVATE Qt6::Widgets)
    set_property(TARGET AgentLiveQwenView PROPERTY FOLDER "View/Tests")
    add_test(NAME Agent.Desktop.LiveQwen
        COMMAND "${CMAKE_COMMAND}"
            "-Dagent=$<TARGET_FILE:AgentApp>" "-Ddriver=$<TARGET_FILE:AgentLiveQwenView>"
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
        COMMAND "${CMAKE_COMMAND}" "-Dagent=$<TARGET_FILE:AgentApp>" "-Ddriver=$<TARGET_FILE:AgentLiveProjectReadView>"
            "-Dscratch=${CMAKE_CURRENT_BINARY_DIR}/live-project-read/$<CONFIG>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckLiveProjectRead.cmake")
    set_tests_properties(Agent.Desktop.LiveProjectRead PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=${live_qpa}"
        LABELS "integration;local-qwen" RESOURCE_LOCK local_qwen TIMEOUT 930)
endif()
