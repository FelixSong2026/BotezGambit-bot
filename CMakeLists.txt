cmake_minimum_required(VERSION 3.16)
project(BotezGambit LANGUAGES CXX)

if(NOT UNIX)
    message(FATAL_ERROR "BotezGambit currently requires a POSIX-compatible system.")
endif()

find_package(CURL REQUIRED)
find_package(Threads REQUIRED)

add_executable(botez-gambit src/main.cpp)
target_compile_features(botez-gambit PRIVATE cxx_std_17)
target_compile_options(botez-gambit PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(botez-gambit PRIVATE CURL::libcurl Threads::Threads)

include(CTest)
if(BUILD_TESTING)
    add_executable(json-smoke tests/json_smoke.cpp)
    target_compile_features(json-smoke PRIVATE cxx_std_17)
    add_test(NAME json-smoke COMMAND json-smoke)
endif()
