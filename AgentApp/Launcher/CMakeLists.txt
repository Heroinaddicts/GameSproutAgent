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

include("${agentapp_root}/CMake/EnsureCodexRelease.cmake")

# FindPython's unrestricted search can pick up a different interpreter from a
# developer shell or an active virtualenv. Prefer registered CPython on Windows.
function(agent_windows_python output)
    foreach(hive IN ITEMS HKEY_LOCAL_MACHINE HKEY_CURRENT_USER)
        set(key "${hive}\\SOFTWARE\\Python\\PythonCore")
        if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
            cmake_host_system_information(RESULT tags QUERY WINDOWS_REGISTRY "${key}" SUBKEYS VIEW BOTH)
        else()
            # Older CMake can read individual registry values but cannot enumerate keys.
            set(tags)
            foreach(minor RANGE 9 15)
                list(APPEND tags "3.${minor}" "3.${minor}-arm64" "3.${minor}-32")
            endforeach()
        endif()
        list(SORT tags COMPARE NATURAL ORDER DESCENDING)
        foreach(tag IN LISTS tags)
            if(NOT tag MATCHES "^3[.](9|[1-9][0-9]+)(-[a-zA-Z0-9]+)?$")
                continue()
            endif()
            get_filename_component(exe "[${key}\\${tag}\\InstallPath;ExecutablePath]" ABSOLUTE)
            if(EXISTS "${exe}" AND NOT IS_DIRECTORY "${exe}")
                set(${output} "${exe}" PARENT_SCOPE)
                return()
            endif()
        endforeach()
    endforeach()
    message(FATAL_ERROR "No registered Python 3.9+ interpreter. Set -DPython3_EXECUTABLE=<absolute python.exe path>.")
endfunction()

if(APPLE AND "${Python3_EXECUTABLE}" STREQUAL "")
    set(Python3_EXECUTABLE "/usr/bin/python3")
elseif(CMAKE_HOST_WIN32 AND "${Python3_EXECUTABLE}" STREQUAL "")
    agent_windows_python(Python3_EXECUTABLE)
endif()
if(NOT "${Python3_EXECUTABLE}" STREQUAL "")
    agent_codex_check_python("${Python3_EXECUTABLE}")
endif()
find_package(Python3 3.9 REQUIRED MODULE COMPONENTS Interpreter)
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

# Check the installed runtime even when AgentApp needs no relink. Under CMP0112
# the two path components do not add a reverse dependency on the executable.
add_custom_target(AgentAppCodexRelease
    COMMAND "${CMAKE_COMMAND}"
        "-Drelease=$<CONFIG:Release>"
        "-Dpython=${Python3_EXECUTABLE}"
        "-Dapp=$<TARGET_FILE_DIR:AgentApp>/$<TARGET_FILE_NAME:AgentApp>"
        "-Darch=${codex_arch}"
        "-Dstamp=${codex_manifest_dir}/CodexManifest.h"
        ${codex_options}
        -P "${agentapp_root}/CMake/EnsureCodexRelease.cmake"
    BYPRODUCTS "$<$<CONFIG:Release>:${codex_manifest_dir}/CodexManifest.h>"
    VERBATIM)
add_dependencies(AgentApp AgentAppCodexRelease)

if(APPLE)
    add_subdirectory(IsolationHost)
    add_dependencies(AgentApp AgentIsolationHost)
endif()

if(WIN32)
    # Codex recognises PowerShell by its basename. Keep this entry point in
    # a private directory, never on PATH or beside the user's applications.
    set(command_host_dir "${agent_bin}/GameSproutCommandHost")
    add_executable(AgentAppCommandHost WindowsCommandHost.cpp WindowsCommandHost.rc)
    target_compile_features(AgentAppCommandHost PRIVATE cxx_std_20)
    target_compile_options(AgentAppCommandHost PRIVATE "$<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/utf-8>")
    target_link_libraries(AgentAppCommandHost PRIVATE Qt6::Core shell32 ole32 advapi32)
    set_target_properties(AgentAppCommandHost PROPERTIES
        OUTPUT_NAME powershell RUNTIME_OUTPUT_DIRECTORY "${command_host_dir}")
    add_custom_target(AgentAppCommandRuntime
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${command_host_dir}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:Qt6::Core>" "${command_host_dir}"
        VERBATIM)
    add_dependencies(AgentAppCommandHost AgentAppCommandRuntime)
    add_dependencies(AgentApp AgentAppCommandHost)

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
# The host discovers every shared library in Logic/View. An incremental
# build must retire the former dock together with the executable.
add_custom_command(TARGET AgentApp POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${agent_bin}/Logic/Module" "${agent_bin}/Logic/View"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${agent_bin}/Logic/View/ConsoleUI${CMAKE_SHARED_MODULE_SUFFIX}"
    VERBATIM)

if(BUILD_TESTING)
    agent_add_host(AgentAppTestHost)
    target_sources(AgentAppTestHost PRIVATE ../Tests/TestHostBootstrap.h)
    target_compile_definitions(AgentAppTestHost PRIVATE AGENTAPP_TEST_HOST)
    # Only AgentApp stages the shared libraries and plugins beside both hosts.
    add_dependencies(AgentAppTestHost AgentApp AgentAppCodexRelease)
    add_test(NAME Agent.FoundationLifecycle COMMAND AgentAppTestHost --smoke-test)
    set_tests_properties(Agent.FoundationLifecycle PROPERTIES TIMEOUT 60 ENVIRONMENT
        "QT_QPA_PLATFORM=offscreen;AGENTAPP_DATA_DIR=${CMAKE_CURRENT_BINARY_DIR}/smoke-profile/$<CONFIG>")
endif()
