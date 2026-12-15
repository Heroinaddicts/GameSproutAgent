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

# Both the full build and a stand-alone component must derive the same identity.
# Track edits as well as added/removed files, independent of checkout path and EOL.
find_package(Qt6 REQUIRED COMPONENTS Core)
file(GLOB_RECURSE agent_public_headers CONFIGURE_DEPENDS RELATIVE "${agentapp_root}"
    "${agentapp_root}/Modules/Interface/*.h" "${agentapp_root}/Modules/Interface/*.hpp"
    "${agentapp_root}/Views/Interface/*.h" "${agentapp_root}/Views/Interface/*.hpp")
list(APPEND agent_public_headers Launcher/AgentLauncherApi.h)
list(SORT agent_public_headers)
# An existing VS build tree can cache the old compiler patch level after
# an in-place upgrade. AgentLauncherApi.h uses the actual compiling frontend.
set(agent_abi_manifest "${CMAKE_CXX_COMPILER_ID}/${CMAKE_SIZEOF_VOID_P}/Qt${Qt6Core_VERSION}\n")
foreach(header IN LISTS agent_public_headers)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${agentapp_root}/${header}")
    file(READ "${agentapp_root}/${header}" source)
    string(REPLACE "\r\n" "\n" source "${source}")
    string(SHA256 digest "${source}")
    string(APPEND agent_abi_manifest "${header}=${digest}\n")
endforeach()
string(SHA256 agent_abi "${agent_abi_manifest}")
target_compile_definitions(AgentAppLauncherApi INTERFACE "AGENT_PLUGIN_ABI=\"${agent_abi}-$<CONFIG>\"")

set(AGENTAPP_BIN_DIR "" CACHE PATH "Exact host executable directory for this configuration")
if(AGENTAPP_BIN_DIR)
    # Contain a generator expression so multi-config generators do not add a suffix.
    set(agent_bin "$<1:${AGENTAPP_BIN_DIR}>")
else()
    set(agent_bin "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
endif()
include("${agentapp_root}/CMake/AgentPlugins.cmake")
