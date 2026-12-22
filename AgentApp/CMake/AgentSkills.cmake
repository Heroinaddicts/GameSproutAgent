# The launcher depends on CodexAdapterModule, also when built directly in VS.
# Build the registration manifest before compiling that module. Recheck the
# actual directory on incremental builds even when nothing needs relinking.
if(NOT TARGET AgentApp)
    include("${agentapp_root}/CMake/AgentPython.cmake")
endif()
set(skill_stamp_dir "${CMAKE_CURRENT_BINARY_DIR}/skills/$<CONFIG>")
set(skill_tools)
if(WIN32)
    set(AGENTAPP_SKILL_TOOLS_SHA256 "" CACHE STRING "Fingerprint of the Windows tool selection verified by Setup.ps1")
    string(LENGTH "${AGENTAPP_SKILL_TOOLS_SHA256}" hash_length)
    if(NOT hash_length EQUAL 64 OR NOT AGENTAPP_SKILL_TOOLS_SHA256 MATCHES "^[0-9a-f]+$")
        message(FATAL_ERROR "Prepare the Windows engineering tools with Setup.ps1 -Mode Prepare before configuring.")
    endif()
    list(APPEND skill_tools --tools "${CMAKE_BINARY_DIR}/_prepare/${AGENTAPP_SKILL_TOOLS_SHA256}.json")
endif()
add_custom_target(AgentAppSkills
    COMMAND "${Python3_EXECUTABLE}" -I -S -B "${agentapp_root}/Tools/Skills/deploy.py" ${skill_tools}
        --app "${agent_bin}/AgentApp${CMAKE_EXECUTABLE_SUFFIX}"
        --stamp "${skill_stamp_dir}/AgentSkillsManifest.h"
    BYPRODUCTS "${skill_stamp_dir}/AgentSkillsManifest.h"
    COMMENT "Checking the bundled Codex engineering skills"
    VERBATIM)
add_dependencies(CodexAdapterModule AgentAppSkills)
target_include_directories(CodexAdapterModule PRIVATE "${skill_stamp_dir}")
set_property(TARGET AgentAppSkills PROPERTY FOLDER CMake)
