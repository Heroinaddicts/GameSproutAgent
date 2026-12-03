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
