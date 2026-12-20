# Keep the developer/test layout flat. Assemble a clean product from named
# targets only, so old files under Logic cannot become part of a release.
if(NOT TARGET Qt6::macdeployqt)
    message(FATAL_ERROR "macOS packaging requires macdeployqt from the selected Qt6 installation.")
endif()
target_compile_definitions(AgentPlatformProbe PRIVATE AGENTAPP_MAC_BUNDLE)
target_compile_definitions(AgentIsolationHost PRIVATE AGENTAPP_MAC_BUNDLE)
foreach(runtime IN ITEMS PYTHON NODE REA)
    set(option "AGENTAPP_MAC_${runtime}_ROOT")
    string(TOLOWER "${runtime}" directory)
    if(DEFINED ${option})
        agent_codex_check_path("${option}" "${${option}}")
    endif()
    set(${option} "${agentapp_root}/../build-tools/macos/${directory}" CACHE PATH
        "Absolute macOS ${runtime} distribution root to embed in AgentApp.app")
endforeach()

set(product_files)
foreach(kind IN ITEMS Module View)
    get_property(components DIRECTORY "${agentapp_root}/${kind}s" PROPERTY SUBDIRECTORIES)
    foreach(component IN LISTS components)
        get_property(targets DIRECTORY "${component}" PROPERTY BUILDSYSTEM_TARGETS)
        foreach(target IN LISTS targets)
            get_target_property(type "${target}" TYPE)
            if(type STREQUAL "MODULE_LIBRARY")
                list(APPEND product_files --plugin "${kind}" "$<TARGET_FILE:${target}>")
            endif()
        endforeach()
    endforeach()
endforeach()
add_custom_target(AgentAppBundle ALL
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_LIST_DIR}/MacBundle.py"
        --config "$<CONFIG>" --version "${PROJECT_VERSION}" --app "$<TARGET_FILE:AgentApp>"
        --foundation "$<TARGET_FILE:Foundation::Foundation>" --qt "$<TARGET_FILE:Qt6::macdeployqt>"
        --python "${AGENTAPP_MAC_PYTHON_ROOT}" --node "${AGENTAPP_MAC_NODE_ROOT}"
        --rea "${AGENTAPP_MAC_REA_ROOT}" --helper "$<TARGET_FILE:AgentPlatformProbe>"
        --helper "$<TARGET_FILE:AgentIsolationHost>" --isolation "${CMAKE_BINARY_DIR}/isolation"
        --guest-header "$<TARGET_PROPERTY:AgentIsolationHost,BINARY_DIR>/Guest.h"
        ${product_files} ${AGENTAPP_CODEX_VERIFY_ARGS}
    DEPENDS AgentApp AgentIsolationHost
    COMMENT "Assembling and verifying AgentApp.app for ${AGENTAPP_MAC_ARCH}"
    VERBATIM)
