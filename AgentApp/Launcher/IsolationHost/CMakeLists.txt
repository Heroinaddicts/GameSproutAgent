cmake_minimum_required(VERSION 3.21)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(AgentIsolationHost LANGUAGES CXX)
    get_filename_component(agentapp_root "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
    set(agent_bin "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
    set(Python3_EXECUTABLE /usr/bin/python3)
    find_package(Qt6 REQUIRED COMPONENTS Core)
endif()
if(NOT APPLE OR NOT IS_ABSOLUTE "${Python3_EXECUTABLE}")
    message(FATAL_ERROR "AgentIsolationHost requires macOS and an absolute Python interpreter.")
endif()
if(DEFINED AGENTAPP_MAC_GUEST_ROOT AND NOT IS_ABSOLUTE "${AGENTAPP_MAC_GUEST_ROOT}")
    message(FATAL_ERROR "AGENTAPP_MAC_GUEST_ROOT must be absolute.")
endif()
get_filename_component(default_guest "${agentapp_root}/../build-tools/macos" ABSOLUTE)
set(AGENTAPP_MAC_GUEST_ROOT "${default_guest}" CACHE PATH "Approved arm64 guest inputs")
set(tools "${agentapp_root}/Tools/MacIsolation")
set(image "${CMAKE_BINARY_DIR}/isolation")
set(header "${CMAKE_CURRENT_BINARY_DIR}/Guest.h")
set(components "${image}/vfkit" "${image}/Image" "${image}/initramfs.gz")
add_custom_command(OUTPUT "${header}" ${components}
    COMMAND "${Python3_EXECUTABLE}" -I -B "${tools}/assemble.py"
        --source "${AGENTAPP_MAC_GUEST_ROOT}" --output "${image}" --header "${header}"
    DEPENDS "${tools}/assemble.py" "${tools}/guest.lock.json" "${tools}/init" "${tools}/runner.py"
        "${agentapp_root}/Modules/ToolRunModule/isolated_exec.py"
        "${agentapp_root}/Modules/Shared/DocumentLimits.def"
        "${AGENTAPP_MAC_GUEST_ROOT}/guest-deps/vfkit"
        "${AGENTAPP_MAC_GUEST_ROOT}/guest-deps/vmlinux-arm64"
        "${AGENTAPP_MAC_GUEST_ROOT}/guest-root/rootfs.tar"
    COMMENT "Verifying and assembling the offline Linux guest" VERBATIM)
add_custom_target(AgentIsolationGuest
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${agent_bin}/isolation"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${components} "${agent_bin}/isolation"
    DEPENDS "${header}" ${components} VERBATIM)
add_executable(AgentIsolationHost main.cpp)
target_include_directories(AgentIsolationHost PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_features(AgentIsolationHost PRIVATE cxx_std_20)
target_link_libraries(AgentIsolationHost PRIVATE Qt6::Core)
set_target_properties(AgentIsolationHost PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
add_dependencies(AgentIsolationHost AgentIsolationGuest)
