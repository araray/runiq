cmake_minimum_required(VERSION 3.15)
project(runiq LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(runiq src/runiq.cpp)

# On Windows, request Unicode and a sane console
if (MSVC)
    target_compile_definitions(runiq PRIVATE UNICODE _UNICODE)
    target_compile_options(runiq PRIVATE /W4 /permissive-)
else()
    target_compile_options(runiq PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Install
include(GNUInstallDirs)
install(TARGETS runiq RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
