cmake_minimum_required(VERSION 3.21)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(ProjectUI LANGUAGES CXX)
    set_property(GLOBAL PROPERTY USE_FOLDERS ON)
endif()
include("${CMAKE_CURRENT_LIST_DIR}/../../Launcher/Launcher.cmake")
agent_add_plugin(View ProjectUI)
find_package(Qt6 REQUIRED COMPONENTS Network)
target_link_libraries(ProjectUI PRIVATE Qt6::Network)
set_property(TARGET ProjectUI PROPERTY FOLDER View)

# Keep the blocking supervisor check outside the lifetime of the UI plugin.
add_executable(AgentPlatformProbe ../PlatformProbe.cpp)
target_link_libraries(AgentPlatformProbe PRIVATE Qt6::Core)
target_compile_features(AgentPlatformProbe PRIVATE cxx_std_20)
set_target_properties(AgentPlatformProbe PROPERTIES FOLDER View RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
set(isolation_source "${agentapp_root}/Modules/ToolRunModule")
qt6_add_resources(AgentPlatformProbe "platform_probe"
    PREFIX "/gamesprout/isolation" BASE "${isolation_source}"
    FILES "${isolation_source}/isolated_exec.py")
if(APPLE)
    qt6_add_resources(AgentPlatformProbe "platform_limits"
        PREFIX "/gamesprout/isolation" BASE "${agentapp_root}/Modules/Shared"
        FILES "${agentapp_root}/Modules/Shared/DocumentLimits.def")
    if(TARGET AgentIsolationHost)
        add_dependencies(AgentPlatformProbe AgentIsolationHost)
    endif()
endif()
if(MSVC)
    target_compile_options(AgentPlatformProbe PRIVATE /utf-8)
endif()
add_dependencies(ProjectUI AgentPlatformProbe)
