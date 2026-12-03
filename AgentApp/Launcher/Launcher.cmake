include_guard(GLOBAL)

# Public build entry for the app and for individually configured components.
get_filename_component(agentapp_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(foundation_dir "${agentapp_root}/../Foundation")
if(NOT EXISTS "${foundation_dir}/FoundationApi.cmake")
    message(FATAL_ERROR "Missing Foundation submodule. Run git submodule update --init Foundation.")
endif()
include("${foundation_dir}/ParallelBuild.cmake")
include("${foundation_dir}/FoundationApi.cmake")
FoundationGetBinDirectory(foundation_bin)
if(MSVC)
    set(AGENTAPP_FOUNDATION_DEBUG_BIN_DIR "" CACHE PATH "Optional separate Debug Foundation SDK binary directory")
    set(foundation_debug_bin "${AGENTAPP_FOUNDATION_DEBUG_BIN_DIR}")
    if(NOT foundation_debug_bin)
        set(foundation_debug_bin "${foundation_bin}/Debug")
        # A standalone Debug SDK supplied via FOUNDATION_BIN_DIR is also supported.
        if(NOT IS_DIRECTORY "${foundation_debug_bin}" AND EXISTS "${foundation_bin}/Utils/debug/FoundationUtils.lib")
            set(foundation_debug_bin "${foundation_bin}")
        endif()
    endif()
    set_property(TARGET Foundation::Utils PROPERTY IMPORTED_LOCATION_DEBUG
        "${foundation_debug_bin}/Utils/debug/FoundationUtils.lib")
endif()

add_library(AgentAppLauncherApi INTERFACE)
add_library(AgentApp::LauncherApi ALIAS AgentAppLauncherApi)
target_compile_features(AgentAppLauncherApi INTERFACE cxx_std_20)
target_include_directories(AgentAppLauncherApi INTERFACE
    "${CMAKE_CURRENT_LIST_DIR}"
    "${agentapp_root}/Modules/Interface"
    "${agentapp_root}/Views/Interface")
target_link_libraries(AgentAppLauncherApi INTERFACE Foundation::FoundationApi)

set(AGENTAPP_BIN_DIR "" CACHE PATH "Exact host executable directory for this configuration")
if(AGENTAPP_BIN_DIR)
    # Contain a generator expression so multi-config generators do not add a suffix.
    set(agent_bin "$<1:${AGENTAPP_BIN_DIR}>")
else()
    set(agent_bin "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
endif()
include("${agentapp_root}/CMake/AgentPlugins.cmake")
