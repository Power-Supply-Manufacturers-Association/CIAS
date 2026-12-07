cmake_minimum_required(VERSION 3.19)   # string(JSON) for the PEAS discriminator list
project(CIAS LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if (CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /bigobj /Ox /W0")
    set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS ON)
else ()
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

include(FetchContent)
message(STATUS "Fetching nlohmann/json")
FetchContent_Declare(json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG tags/v3.11.3)
FetchContent_MakeAvailable(json)

# CIAS conversion library (consumed by downstream C++ repos, e.g. Kirchhoff):
#   CiasConverter        — the CiasCircuit struct + JSON (de)serialization
#   CiasCircuitConverter — CIAS atom-brick -> ngspice/LTspice cards
# The PEAS sibling repo supplies resolve_dimensional_values (header-only).
if (NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../PEAS/src/DimensionJson.hpp")
    message(FATAL_ERROR "PEAS sibling repo not found next to CIAS — the PSMA workspace layout is required")
endif()
add_library(CIAS STATIC
    src/CiasConverter.cpp
    src/CiasCircuitConverter.cpp)
target_include_directories(CIAS PUBLIC src "${CMAKE_CURRENT_SOURCE_DIR}/../PEAS/src")
target_link_libraries(CIAS PUBLIC nlohmann_json::nlohmann_json)

# validate_cias_structure's discriminator list IS peas.json's top-level oneOf, read here so it cannot
# drift from PEAS (thermistor was missing until August; eight more PEAS discriminators were missing
# after that). Editing peas.json reconfigures. A branch without exactly one discriminator is an error.
set(CIAS_PEAS_JSON "${CMAKE_CURRENT_SOURCE_DIR}/../PEAS/schemas/peas.json")
if (NOT EXISTS "${CIAS_PEAS_JSON}")
    message(FATAL_ERROR "PEAS sibling repo has no schemas/peas.json (${CIAS_PEAS_JSON})")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CIAS_PEAS_JSON}")
file(READ "${CIAS_PEAS_JSON}" _cias_peas)
string(JSON _cias_n LENGTH "${_cias_peas}" oneOf)
if (_cias_n EQUAL 0)
    message(FATAL_ERROR "peas.json has an empty top-level oneOf")
endif()
math(EXPR _cias_last "${_cias_n} - 1")
set(CIAS_PEAS_DISCRIMINATORS "")
foreach(_i RANGE ${_cias_last})
    string(JSON _cias_rn LENGTH "${_cias_peas}" oneOf ${_i} required)
    set(_cias_found "")
    if (_cias_rn GREATER 0)
        math(EXPR _cias_rlast "${_cias_rn} - 1")
        foreach(_j RANGE ${_cias_rlast})
            string(JSON _cias_k GET "${_cias_peas}" oneOf ${_i} required ${_j})
            if (NOT _cias_k STREQUAL "inputs")
                list(APPEND _cias_found "${_cias_k}")
            endif()
        endforeach()
    endif()
    list(LENGTH _cias_found _cias_fn)
    if (NOT _cias_fn EQUAL 1)
        message(FATAL_ERROR "peas.json oneOf[${_i}] has ${_cias_fn} discriminators (expected exactly 1): '${_cias_found}'")
    endif()
    string(APPEND CIAS_PEAS_DISCRIMINATORS "    \"${_cias_found}\",\n")
endforeach()
configure_file(src/PeasDiscriminators.hpp.in
               "${CMAKE_CURRENT_BINARY_DIR}/generated/PeasDiscriminators.hpp" @ONLY)
target_include_directories(CIAS PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")

# PyCIAS — the pip/skbuild Python module. On by default so the package still
# builds standalone; downstream C++ consumers (Kirchhoff) set this OFF.
option(CIAS_BUILD_PYBIND "Build the PyCIAS Python module" ON)
if (CIAS_BUILD_PYBIND AND NOT EMSCRIPTEN)
    message(STATUS "Fetching pybind11 / pybind11_json")
    FetchContent_Declare(pybind11
        GIT_REPOSITORY https://github.com/pybind/pybind11.git
        GIT_TAG v2.13.6)
    FetchContent_Declare(pybind11_json
        GIT_REPOSITORY https://github.com/pybind/pybind11_json.git
        GIT_TAG 0.2.14)
    FetchContent_MakeAvailable(pybind11 pybind11_json)
    pybind11_add_module(PyCIAS src/bindings.cpp)
    target_include_directories(PyCIAS PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${pybind11_json_SOURCE_DIR}/include")
    target_link_libraries(PyCIAS PRIVATE CIAS)
    if (SKBUILD)
        install(TARGETS PyCIAS DESTINATION .)
    endif()
endif()

# Catch2 unit tests for the circuit converter.
option(CIAS_BUILD_TESTS "Build CIAS unit tests" ON)
if (NOT EMSCRIPTEN AND CIAS_BUILD_TESTS)
    # House rule: run the Catch2 binary directly (./cias_tests) — no ctest registration.
    FetchContent_Declare(Catch2
        GIT_REPOSITORY https://github.com/catchorg/Catch2.git GIT_TAG v3.8.1)
    FetchContent_MakeAvailable(Catch2)
    add_executable(cias_tests tests/test_cias_convert.cpp)
    target_link_libraries(cias_tests PRIVATE CIAS Catch2::Catch2WithMain)
    # The drift test reads the same peas.json the generated list came from, by absolute path, so it
    # cannot skip when run from a build directory.
    target_compile_definitions(cias_tests PRIVATE CIAS_PEAS_JSON="${CIAS_PEAS_JSON}")
endif()
