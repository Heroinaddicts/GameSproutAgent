# The host trusts the linker output and the source entry point, never hashes
# read from a replaceable deployment beside the executable.
set(rea_private "${CMAKE_CURRENT_BINARY_DIR}/rea/$<CONFIG>")
set_target_properties(AgentReaService PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${rea_private}")
if(APPLE AND NOT BUILD_TESTING)
    # Preserve the linked helper byte-for-byte when sealing the app bundle.
    set_target_properties(AgentReaService PROPERTIES BUILD_WITH_INSTALL_RPATH ON
        INSTALL_RPATH "@executable_path/../Frameworks")
endif()

set(stage_rea "${Python3_EXECUTABLE}" -I -S -B "${CMAKE_CURRENT_LIST_DIR}/StageRea.py"
    --bin "${agent_bin}" --build "${rea_private}")
set(rea_libraries)
if(WIN32)
    find_package(Qt6 REQUIRED COMPONENTS Concurrent Network)
    list(APPEND rea_libraries COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "$<TARGET_FILE:Qt6::Concurrent>" "$<TARGET_FILE:Qt6::Network>" "${agent_bin}")
endif()
add_custom_target(AgentAppRea
    COMMAND ${stage_rea}
    ${rea_libraries}
    BYPRODUCTS "${rea_private}/ReaManifest.h"
    COMMENT "Verifying and staging the REA service and native MCP entry"
    VERBATIM)
add_dependencies(AgentAppRea AgentReaService)
set_property(TARGET AgentAppRea PROPERTY FOLDER CMake)
add_dependencies(AgentApp AgentAppRea)
target_include_directories(AgentApp PRIVATE "${rea_private}")

if(BUILD_TESTING)
    add_custom_target(AgentAppMcpFixture
        COMMAND ${stage_rea} --fixture
        BYPRODUCTS "${rea_private}/McpFixtureManifest.h"
        VERBATIM)
    set_property(TARGET AgentAppMcpFixture PROPERTY FOLDER CMake)
    add_dependencies(AgentAppTestHost AgentAppRea AgentAppMcpFixture)
    target_include_directories(AgentAppTestHost PRIVATE "${rea_private}")
endif()
