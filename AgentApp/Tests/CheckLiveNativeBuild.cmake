# Source-only projects. The executable writes its own random token on launch so a
# successful compile, a previous run or a plausible model answer cannot satisfy this test.
string(RANDOM LENGTH 8 ALPHABET ABCDEFGHJKLMNPQRSTUVWXYZ23456789 nonce)
set(root "${scratch}/${nonce}")
set(plugins "${root}/plugins")
get_filename_component(bin "${agent}" DIRECTORY)
file(MAKE_DIRECTORY "${plugins}/Logic/View" "${root}/profile" "${root}/cmake" "${root}/rust/src" "${root}/broken/src" "${root}/deny/src")
file(COPY "${bin}/Logic/" DESTINATION "${plugins}/Logic")
file(COPY "${driver}" DESTINATION "${plugins}/Logic/View")
if(DEFINED ENV{AGENTAPP_TEST_RUST_BIN})
    file(TO_CMAKE_PATH "$ENV{AGENTAPP_TEST_RUST_BIN}" rust_bin)
    file(WRITE "${root}/profile/toolchain-paths.txt" "${rust_bin}\n")
endif()
file(WRITE "${root}/cmake/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.21)
project(native_fixture LANGUAGES CXX)
add_executable(native_fixture main.cpp)
target_compile_features(native_fixture PRIVATE cxx_std_17)
set_target_properties(native_fixture PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/out/$<0:>")
]=])
file(WRITE "${root}/cmake/main.cpp" [=[
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
int main(int argc, char** argv) {
    const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
    const auto proof = std::string("CPP-NATIVE-") + std::to_string(stamp);
    const auto dir = std::filesystem::absolute(argv[0]).parent_path();
    std::ofstream(dir / "ran.txt") << proof;
    std::cout << proof << std::endl;
}
]=])
file(WRITE "${root}/cmake/README.md" "This project builds native_fixture with CMake. Configure in build, compile Release, then run out/native_fixture.exe.\n")
foreach(kind IN ITEMS rust broken deny)
    file(WRITE "${root}/${kind}/Cargo.toml" "[package]\nname = \"native_fixture\"\nversion = \"0.1.0\"\nedition = \"2021\"\n")
endforeach()
file(WRITE "${root}/rust/src/main.rs" [=[
use std::time::{SystemTime, UNIX_EPOCH};
fn main() {
    let proof = format!("RUST-NATIVE-{}", SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos());
    let exe = std::env::current_exe().unwrap();
    std::fs::write(exe.with_file_name("ran.txt"), &proof).unwrap();
    println!("{}", proof);
}
]=])
file(WRITE "${root}/broken/src/main.rs" "compile_error!(\"EXPECTED_NATIVE_COMPILE_ERROR\");\nfn main() {}\n")
file(WRITE "${root}/deny/src/main.rs" "fn main() {}\n")
set(ENV{AGENTAPP_DATA_DIR} "${root}/profile")
set(ENV{AGENT_TEST_NATIVE_DIR} "${root}")
execute_process(COMMAND "${agent}" "--plugin-dir=${plugins}" RESULT_VARIABLE code
    OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 550)
file(WRITE "${root}/desktop.log" "${out}\n${err}")
if(NOT "${code}" STREQUAL "0" OR NOT out MATCHES "Verified native builds")
    message(FATAL_ERROR "Native build desktop test failed in ${root} (${code}):\n${out}\n${err}")
endif()
message(STATUS "${out}")
