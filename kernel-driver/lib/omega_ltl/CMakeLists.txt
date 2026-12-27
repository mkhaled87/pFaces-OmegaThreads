cmake_minimum_required(VERSION 3.22...3.31)
project(omega_ltl LANGUAGES CXX)

add_library(omega_ltl STATIC
    src/MiniBdd.cpp
    src/LtlFormula.cpp
    src/SymbolicDpa.cpp
    src/LtlToDpa.cpp
)

target_compile_features(omega_ltl PUBLIC cxx_std_17)
set_target_properties(omega_ltl PROPERTIES POSITION_INDEPENDENT_CODE ON)

target_include_directories(omega_ltl PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
