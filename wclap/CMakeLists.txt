# coopiano as a WebCLAP, built by https://github.com/plugin-circuit-external/circuit-forge
cmake_minimum_required(VERSION 3.24)
project(coopiano_wclap VERSION 0.2026.1014 LANGUAGES C CXX ASM) # upstream has no releases: the date of its commit

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include("${CIRCUIT_FORGE}/cmake/circuit-forge.cmake")

set(BUNDLE "${CMAKE_CURRENT_BINARY_DIR}/coopiano.wclap")
set(PAGE "${CMAKE_CURRENT_SOURCE_DIR}/ui/index.html")

add_executable(coopiano module.cpp)
target_include_directories(coopiano PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${CIRCUIT_FORGE_CLAP}")
target_compile_definitions(coopiano PRIVATE COOPIANO_VERSION="${PROJECT_VERSION}")
target_compile_options(coopiano PRIVATE -O3)
set_property(TARGET coopiano APPEND PROPERTY LINK_DEPENDS "${PAGE}")
circuit_forge_module(coopiano BUNDLE "${BUNDLE}")
add_custom_command(TARGET coopiano POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${BUNDLE}/ui" "${BUNDLE}/licenses"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${PAGE}" "${BUNDLE}/ui"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/../LICENSE" "${BUNDLE}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/licenses/open-webclap.txt" "${BUNDLE}/licenses"
    VERBATIM)
