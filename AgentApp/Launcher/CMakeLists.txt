find_package(Qt6 REQUIRED COMPONENTS Widgets)
include("${foundation_dir}/FoundationSDK.cmake")
if(MSVC)
    set_target_properties(Foundation::Foundation PROPERTIES
        IMPORTED_LOCATION_DEBUG "${foundation_debug_bin}/Foundation.dll"
        IMPORTED_IMPLIB_DEBUG "${foundation_debug_bin}/Foundation.lib")
endif()
get_target_property(foundation_runtime Foundation::Foundation IMPORTED_LOCATION)
if(NOT EXISTS "${foundation_runtime}" AND NOT (MSVC AND EXISTS "${foundation_debug_bin}/Foundation.dll"))
    message(FATAL_ERROR "Missing Foundation SDK. Build Foundation for the selected configuration or set FOUNDATION_BIN_DIR to its SDK binary directory.")
endif()

add_executable(AgentApp WIN32 main.cpp AgentMainWindow.cpp AgentMainWindow.h AgentMainWindow.ui
    PluginHost.cpp PluginHost.h StartupTrace.h AgentLauncherApi.h Workbench.qrc)
target_link_libraries(AgentApp PRIVATE AgentApp::LauncherApi Foundation::Foundation Qt6::Widgets ${CMAKE_DL_LIBS})
set_target_properties(AgentApp PROPERTIES AUTOUIC ON AUTORCC ON RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")

if(WIN32)
    # Foundation stages its private libraries and matching CRT beside Foundation.dll.
    function(agent_sdk_dlls directory sources outputs)
        file(GLOB names CONFIGURE_DEPENDS LIST_DIRECTORIES false RELATIVE "${directory}" "${directory}/*.dll")
        # Keep the runtime as a required build input even for an unprepared configuration.
        list(APPEND names Foundation.dll)
        list(REMOVE_DUPLICATES names)
        list(TRANSFORM names PREPEND "${directory}/" OUTPUT_VARIABLE inputs)
        list(TRANSFORM names PREPEND "${agent_bin}/" OUTPUT_VARIABLE deployed)
        set(${sources} "${inputs}" PARENT_SCOPE)
        set(${outputs} "${deployed}" PARENT_SCOPE)
    endfunction()
    agent_sdk_dlls("${foundation_bin}" sdk_dlls staged_dlls)
    if(MSVC AND NOT foundation_debug_bin STREQUAL foundation_bin)
        agent_sdk_dlls("${foundation_debug_bin}" debug_dlls staged_debug_dlls)
        set(sdk_dlls "$<IF:$<CONFIG:Debug>,${debug_dlls},${sdk_dlls}>")
        set(staged_dlls "$<IF:$<CONFIG:Debug>,${staged_debug_dlls},${staged_dlls}>")
    endif()
    add_custom_command(OUTPUT "${staged_dlls}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${agent_bin}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${sdk_dlls}" "${agent_bin}"
        DEPENDS "${sdk_dlls}"
        COMMENT "Staging Foundation runtime libraries"
        COMMAND_EXPAND_LISTS
        VERBATIM)
    target_sources(AgentApp PRIVATE "${agent_bin}/Foundation.dll")
    add_custom_command(TARGET AgentApp POST_BUILD
        COMMAND Qt6::windeployqt --no-translations --no-compiler-runtime
            --dir "$<TARGET_FILE_DIR:AgentApp>" "$<TARGET_FILE:AgentApp>"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${agent_bin}/platforms"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:Qt6::QOffscreenIntegrationPlugin>" "${agent_bin}/platforms"
        VERBATIM)
endif()
add_custom_command(TARGET AgentApp POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${agent_bin}/Logic/Module" "${agent_bin}/Logic/View"
    VERBATIM)

if(BUILD_TESTING)
    add_test(NAME Agent.FoundationLifecycle COMMAND AgentApp --smoke-test)
    set_tests_properties(Agent.FoundationLifecycle PROPERTIES TIMEOUT 60 ENVIRONMENT
        "QT_QPA_PLATFORM=offscreen;AGENTAPP_DATA_DIR=${CMAKE_CURRENT_BINARY_DIR}/smoke-profile/$<CONFIG>")
endif()
