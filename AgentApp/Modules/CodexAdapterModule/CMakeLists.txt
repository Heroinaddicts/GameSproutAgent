cmake_minimum_required(VERSION 3.21)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(CodexAdapterModule LANGUAGES CXX)
    set_property(GLOBAL PROPERTY USE_FOLDERS ON)
endif()
include("${CMAKE_CURRENT_LIST_DIR}/../../Launcher/Launcher.cmake")
agent_add_plugin(Module CodexAdapterModule)
target_sources(CodexAdapterModule PRIVATE ../AgentRunModule/RolloutHistory.cpp)
find_package(Qt6 REQUIRED COMPONENTS Core HttpServer)
target_link_libraries(CodexAdapterModule PRIVATE Qt6::Core Qt6::HttpServer)
if(EXISTS "${agentapp_root}/../codex_source/codex-rs/models-manager/prompt.md")
    set_target_properties(CodexAdapterModule PROPERTIES AUTORCC ON)
    target_sources(CodexAdapterModule PRIVATE catalog.qrc)
else()
    message(STATUS "Codex model prompt unavailable; CodexAdapterModule will use the installed Codex model catalog.")
endif()
if(WIN32)
    # windeployqt follows the launcher imports; the MCP listener is loaded from a plugin.
    add_custom_command(TARGET CodexAdapterModule POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:Qt6::Network>" "$<TARGET_FILE:Qt6::WebSockets>"
            "$<TARGET_FILE:Qt6::HttpServer>" "${agent_bin}"
        VERBATIM)
endif()
set_property(TARGET CodexAdapterModule PROPERTY FOLDER Module)
