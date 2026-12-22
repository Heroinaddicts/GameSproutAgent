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

set(codex_manifest_dir "${CMAKE_CURRENT_BINARY_DIR}/codex/$<CONFIG>")
function(agent_add_host target)
    add_executable(${target} WIN32 main.cpp AgentMainWindow.cpp AgentMainWindow.h AgentMainWindow.ui
        PluginHost.cpp PluginHost.h StartupTrace.h AgentLauncherApi.h Workbench.qrc)
    target_link_libraries(${target} PRIVATE AgentApp::LauncherApi Foundation::Foundation Qt6::Widgets ${CMAKE_DL_LIBS})
    if(WIN32)
        target_link_libraries(${target} PRIVATE bcrypt)
    endif()
    set_target_properties(${target} PROPERTIES AUTOUIC ON AUTORCC ON RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
    target_include_directories(${target} PRIVATE "$<$<CONFIG:Release>:${codex_manifest_dir}>")
    target_compile_definitions(${target} PRIVATE "$<$<CONFIG:Release>:AGENTAPP_CODEX_RELEASE>")
endfunction()
agent_add_host(AgentApp)

include("${agentapp_root}/CMake/AgentPython.cmake")
set(Python3_EXECUTABLE "${Python3_EXECUTABLE}" PARENT_SCOPE)
set(AGENTAPP_CODEX_PYTHON "${Python3_EXECUTABLE}" PARENT_SCOPE)

# Validate untyped -D values before CMake can convert a relative CACHE PATH
# to an absolute path using the directory where configure happened to run.
set(codex_paths TARGET_DIR CARGO_CONFIG GIT CARGO RUSTC CARGO_HOME RELEASE_PACKAGE)
foreach(option IN LISTS codex_paths)
    if(NOT "${AGENTAPP_CODEX_${option}}" STREQUAL "")
        agent_codex_check_path("AGENTAPP_CODEX_${option}" "${AGENTAPP_CODEX_${option}}")
    endif()
endforeach()
set(AGENTAPP_CODEX_TARGET_DIR "${CMAKE_BINARY_DIR}/codex-release-target" CACHE PATH
    "Dedicated Cargo target directory for the AgentApp Release runtime")
set(AGENTAPP_CODEX_CARGO_CONFIG "" CACHE FILEPATH
    "Optional Cargo configuration for building the AgentApp Release runtime")
set(AGENTAPP_CODEX_GIT "" CACHE FILEPATH "Absolute Git executable for Codex deployment and verification")
set(AGENTAPP_CODEX_CARGO "" CACHE FILEPATH "Absolute Cargo executable for Codex Release builds")
set(AGENTAPP_CODEX_RUSTC "" CACHE FILEPATH "Absolute rustc executable for Codex Release builds")
set(AGENTAPP_CODEX_CARGO_HOME "" CACHE PATH "Absolute Cargo home for Codex Release builds")
set(AGENTAPP_CODEX_RELEASE_PACKAGE "" CACHE PATH "Absolute directory of a complete Release codex-runtime package")
option(AGENTAPP_CODEX_OFFLINE "Prohibit Cargo network access for Release preparation" ${WIN32})
set(codex_options)
foreach(option IN LISTS codex_paths)
    string(TOLOWER "${option}" key)
    list(APPEND codex_options "-D${key}=${AGENTAPP_CODEX_${option}}")
endforeach()

set(codex_arch "")
if(APPLE)
    set(codex_arch "${CMAKE_OSX_ARCHITECTURES}")
    if(NOT codex_arch)
        set(codex_arch "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    if(NOT codex_arch MATCHES "^(arm64|x86_64)$")
        message(FATAL_ERROR "Set CMAKE_OSX_ARCHITECTURES to one macOS target (arm64 or x86_64) for the matching Codex runtime.")
    endif()
    set(AGENTAPP_MAC_ARCH "${codex_arch}" PARENT_SCOPE)
elseif(WIN32)
    if(MSVC_CXX_ARCHITECTURE_ID)
        set(codex_arch "${MSVC_CXX_ARCHITECTURE_ID}")
    elseif(CMAKE_VS_PLATFORM_NAME)
        set(codex_arch "${CMAKE_VS_PLATFORM_NAME}")
    elseif(CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
        set(codex_arch "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
    elseif(CMAKE_CXX_COMPILER_TARGET)
        string(REGEX MATCH "^[^-]+" codex_arch "${CMAKE_CXX_COMPILER_TARGET}")
    else()
        set(codex_arch "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
endif()
agent_codex_verify_args(verify_args "${codex_arch}" "${AGENTAPP_CODEX_GIT}")
set(AGENTAPP_CODEX_VERIFY_ARGS "${verify_args}" PARENT_SCOPE)

# A Windows solution must include every bundled tool and its verification
# targets. Fetching archives is a separate, explicit preparation step.
if(WIN32)
    string(TOLOWER "${codex_arch}" engineering_arch)
    if(engineering_arch MATCHES "^(amd64|x86_64)$")
        set(engineering_arch x64)
    endif()
    set(engineering_packages "${agentapp_root}/../build-tools/agent-engineering/${engineering_arch}")
    set(AGENTAPP_ENGINEERING_PACKAGES "" CACHE STRING "Absolute directory of verified offline engineering archives")
    if(AGENTAPP_ENGINEERING_PACKAGES)
        if(NOT IS_ABSOLUTE "${AGENTAPP_ENGINEERING_PACKAGES}" OR NOT IS_DIRECTORY "${AGENTAPP_ENGINEERING_PACKAGES}")
            message(FATAL_ERROR "AGENTAPP_ENGINEERING_PACKAGES must be an existing absolute directory")
        endif()
        set(engineering_packages "${AGENTAPP_ENGINEERING_PACKAGES}")
    endif()
    cmake_path(NORMAL_PATH engineering_packages)
    if(NOT IS_DIRECTORY "${engineering_packages}")
        message(FATAL_ERROR "Missing Windows engineering packages at ${engineering_packages}. Use Setup.ps1 -Mode Check or specify AGENTAPP_ENGINEERING_PACKAGES.")
    endif()
    set(engineering_flags)
    if(engineering_arch STREQUAL "arm64")
        list(APPEND engineering_flags --with-llvm)
    endif()
    add_custom_target(AgentAppEngineeringTools
        COMMAND "${Python3_EXECUTABLE}" -I -S -B "${agentapp_root}/Tools/Toolchains/deploy.py"
            --app "$<TARGET_FILE_DIR:AgentApp>/$<TARGET_FILE_NAME:AgentApp>"
            --arch "${engineering_arch}" --packages "${engineering_packages}" ${engineering_flags}
            --stamp "${CMAKE_CURRENT_BINARY_DIR}/engineering/$<CONFIG>/installed.json"
        COMMENT "Verifying and staging offline engineering tools"
        VERBATIM)
    set_property(TARGET AgentAppEngineeringTools PROPERTY FOLDER CMake)
    add_dependencies(AgentApp AgentAppEngineeringTools)
endif()

# Check the installed runtime even when AgentApp needs no relink. Under CMP0112
# the two path components do not add a reverse dependency on the executable.
add_custom_target(AgentAppCodexRelease
    COMMAND "${CMAKE_COMMAND}"
        "-Drelease=$<CONFIG:Release>"
        "-Dpython=${Python3_EXECUTABLE}"
        "-Dapp=$<TARGET_FILE_DIR:AgentApp>/$<TARGET_FILE_NAME:AgentApp>"
        "-Darch=${codex_arch}"
        "-Dvisual_studio=${CMAKE_GENERATOR_INSTANCE}"
        "-Dwindows_sdk_version=${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}"
        "-Doffline=${AGENTAPP_CODEX_OFFLINE}"
        "-Dstamp=${codex_manifest_dir}/CodexManifest.h"
        ${codex_options}
        -P "${agentapp_root}/CMake/EnsureCodexRelease.cmake"
    BYPRODUCTS "$<$<CONFIG:Release>:${codex_manifest_dir}/CodexManifest.h>"
    VERBATIM)
add_dependencies(AgentApp AgentAppCodexRelease)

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
# An incremental build can still have retired plugins in the host's search
# path. Never clean a user-supplied destination, even if it happens to exist.
if(NOT AGENTAPP_BIN_DIR)
    set(retire_args)
    if(WIN32)
        list(APPEND retire_args --qt-core "$<TARGET_FILE:Qt6::Core>")
    endif()
    add_custom_target(AgentAppRetirePlugins
        COMMAND "${Python3_EXECUTABLE}" -I -B "${agentapp_root}/CMake/RetirePlugins.py"
            "${CMAKE_BINARY_DIR}" "$<CONFIG>" "$<TARGET_FILE_DIR:AgentApp>" ${retire_args}
        VERBATIM)
    add_dependencies(AgentApp AgentAppRetirePlugins)
endif()

if(BUILD_TESTING)
    agent_add_host(AgentAppTestHost)
    target_sources(AgentAppTestHost PRIVATE ../Tests/TestHostBootstrap.h)
    target_compile_definitions(AgentAppTestHost PRIVATE AGENTAPP_TEST_HOST)
    # Only AgentApp stages the shared libraries and plugins beside both hosts.
    add_dependencies(AgentAppTestHost AgentApp AgentAppCodexRelease)
    add_test(NAME Agent.FoundationLifecycle COMMAND AgentAppTestHost --smoke-test)
    set_tests_properties(Agent.FoundationLifecycle PROPERTIES TIMEOUT 60 ENVIRONMENT
        "QT_QPA_PLATFORM=offscreen;AGENTAPP_DATA_DIR=${CMAKE_CURRENT_BINARY_DIR}/smoke-profile/$<CONFIG>;AGENTAPP_CODEX_EXE=;AGENTAPP_REA_ROOT=")
endif()
