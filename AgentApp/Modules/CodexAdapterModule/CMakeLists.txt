cmake_minimum_required(VERSION 3.21)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(CodexAdapterModule LANGUAGES CXX)
    set_property(GLOBAL PROPERTY USE_FOLDERS ON)
endif()
include("${CMAKE_CURRENT_LIST_DIR}/../../Launcher/Launcher.cmake")
agent_add_plugin(Module CodexAdapterModule)
target_compile_definitions(CodexAdapterModule PRIVATE
    AGENT_BUILD_CMAKE="${CMAKE_COMMAND}" AGENT_BUILD_CTEST="${CMAKE_CTEST_COMMAND}")
find_package(Qt6 REQUIRED COMPONENTS Core HttpServer)
target_link_libraries(CodexAdapterModule PRIVATE Qt6::Core Qt6::HttpServer)
if(WIN32)
    # windeployqt follows the launcher imports; the MCP listener is loaded from a plugin.
    add_custom_command(TARGET CodexAdapterModule POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:Qt6::Network>" "$<TARGET_FILE:Qt6::WebSockets>"
            "$<TARGET_FILE:Qt6::HttpServer>" "${agent_bin}"
        VERBATIM)
endif()
set_property(TARGET CodexAdapterModule PROPERTY FOLDER Module)
