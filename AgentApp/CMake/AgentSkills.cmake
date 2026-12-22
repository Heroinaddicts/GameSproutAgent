# The launcher depends on CodexAdapterModule, also when built directly in VS.
# Build the registration manifest before compiling that module. Recheck the
# actual directory on incremental builds even when nothing needs relinking.
if(NOT TARGET AgentApp)
    include("${agentapp_root}/CMake/AgentPython.cmake")
endif()
set(skill_stamp_dir "${CMAKE_CURRENT_BINARY_DIR}/skills/$<CONFIG>")
add_custom_target(AgentAppSkills
    COMMAND "${Python3_EXECUTABLE}" -I -B "${agentapp_root}/Tools/Skills/deploy.py"
        --app "${agent_bin}/AgentApp${CMAKE_EXECUTABLE_SUFFIX}"
        --stamp "${skill_stamp_dir}/AgentSkillsManifest.h"
    BYPRODUCTS "${skill_stamp_dir}/AgentSkillsManifest.h"
    COMMENT "Checking the bundled Codex engineering skills"
    VERBATIM)
add_dependencies(CodexAdapterModule AgentAppSkills)
target_include_directories(CodexAdapterModule PRIVATE "${skill_stamp_dir}")
set_property(TARGET AgentAppSkills PROPERTY FOLDER CMake)
