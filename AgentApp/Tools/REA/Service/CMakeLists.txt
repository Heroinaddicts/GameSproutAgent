find_package(Qt6 REQUIRED COMPONENTS Core Concurrent Network)
add_executable(AgentReaService main.cpp rea.qrc)
target_compile_features(AgentReaService PRIVATE cxx_std_20)
target_include_directories(AgentReaService PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../../../Modules/Interface"
    "${CMAKE_CURRENT_LIST_DIR}/../../../Modules/ToolRunModule")
target_link_libraries(AgentReaService PRIVATE Qt6::Core Qt6::Concurrent Qt6::Network)
set_target_properties(AgentReaService PROPERTIES AUTORCC ON FOLDER Tools
    RUNTIME_OUTPUT_DIRECTORY "${agent_bin}")
if(MSVC)
    target_compile_options(AgentReaService PRIVATE /utf-8 /bigobj)
    target_compile_definitions(AgentReaService PRIVATE NOMINMAX)
endif()
