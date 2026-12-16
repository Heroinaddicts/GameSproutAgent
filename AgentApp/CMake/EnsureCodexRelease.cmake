cmake_minimum_required(VERSION 3.21)

if(NOT release)
    return()
endif()
if(NOT python OR NOT EXISTS "${python}")
    message(FATAL_ERROR "AgentApp Release requires Python 3.9 or newer to verify GameSproutCodex. Configure Python3_EXECUTABLE and rerun CMake.")
endif()
if(NOT IS_ABSOLUTE "${target_dir}")
    message(FATAL_ERROR "AGENTAPP_CODEX_TARGET_DIR must be an absolute path to a dedicated Cargo target directory.")
endif()

set(extra_args)
if(NOT "${cargo_config}" STREQUAL "")
    list(APPEND extra_args --cargo-config "${cargo_config}")
endif()
get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
execute_process(
    COMMAND "${python}" -I -B "${root}/Tools/Codex/deploy.py"
        --config Release --app "${app}" --ensure-release "${target_dir}" ${extra_args}
    COMMAND_ERROR_IS_FATAL ANY)
