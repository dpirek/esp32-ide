cmake_minimum_required(VERSION 3.16)
project(esp32_ide LANGUAGES CXX)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4>=4.12)

add_executable(esp32-ide main.cpp)
target_compile_features(esp32-ide PRIVATE cxx_std_17)
target_link_libraries(esp32-ide PRIVATE PkgConfig::GTK4)
target_compile_options(esp32-ide PRIVATE -Wall -Wextra -Wpedantic)
