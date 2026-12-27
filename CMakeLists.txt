cmake_minimum_required(VERSION 3.22...3.31)

# Name of the project
project(pFaces-OmegaThreads)

if(APPLE)
    set(CMAKE_MACOSX_RPATH ON)
endif()

# Include CMake configs for pFaces
if("$ENV{PFACES_SDK_ROOT}" STREQUAL "")
  message(FATAL_ERROR "Please make sure pFaces is installed correctly (PFACES_SDK_ROOT is not set).")
else()
  include($ENV{PFACES_SDK_ROOT}/pfaces_kernel.cmake)
endif()

# Built-in C++17 LTL -> Minimal Symbolic DPA library (omega_ltl)
add_subdirectory("./kernel-driver/lib/omega_ltl/")

# Kernel and its sources
set(PFACES_KERNEL omega)
set(PFACES_KERNEL_SOURCES
    ${PROJECT_SOURCE_DIR}/kernel-driver/func_implement.cpp
    ${PROJECT_SOURCE_DIR}/kernel-driver/func_solve_pgame.cpp
    ${PROJECT_SOURCE_DIR}/kernel-driver/func_construct_pgame.cpp
    ${PROJECT_SOURCE_DIR}/kernel-driver/func_construct_symmodel.cpp
    ${PROJECT_SOURCE_DIR}/kernel-driver/func_discover_u_aps.cpp
    ${PROJECT_SOURCE_DIR}/kernel-driver/func_discover_x_aps.cpp
    ${PROJECT_SOURCE_DIR}/kernel-driver/omegaImplementation.cpp
    ${PROJECT_SOURCE_DIR}/kernel-driver/omegaParityGames.cpp
    ${PROJECT_SOURCE_DIR}/kernel-driver/omegaControlProblem.cpp
    ${PROJECT_SOURCE_DIR}/kernel-driver/omegaDpa.cpp
    ${PROJECT_SOURCE_DIR}/kernel-driver/omegaUtils.cpp
    ${PROJECT_SOURCE_DIR}/kernel-driver/omega.cpp
)
set(PFACES_KERNEL_OUT_PATH "${PROJECT_SOURCE_DIR}/kernel-pack")

# Add kernel as shared lib
ADD_LIBRARY(${PFACES_KERNEL} SHARED
    ${PFACES_KERNEL_SOURCES}
)
target_compile_features(${PFACES_KERNEL} PUBLIC cxx_std_17)
target_include_directories(${PFACES_KERNEL} PUBLIC
    $ENV{PFACES_SDK_ROOT}/include
)
target_link_libraries(${PFACES_KERNEL} omega_ltl)

# Include link configs for the kernel.
include($ENV{PFACES_SDK_ROOT}/pfaces_link.cmake)

# Standalone clean-room C++17 unit test executable for omega_ltl
option(OMEGA_BUILD_TESTS "Build standalone C++17 unit tests for omega_ltl" ON)
if(OMEGA_BUILD_TESTS AND EXISTS "${PROJECT_SOURCE_DIR}/tests/unit/test_omega_ltl.cpp")
  add_executable(test_omega_ltl "${PROJECT_SOURCE_DIR}/tests/unit/test_omega_ltl.cpp")
  target_link_libraries(test_omega_ltl PRIVATE omega_ltl)
endif()
