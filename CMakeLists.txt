cmake_minimum_required(VERSION 3.28)
project(my VERSION 0.1.0 LANGUAGES CXX)

find_package(CURL 7.85 REQUIRED)
find_package(nlohmann_json 3.11 REQUIRED)
find_package(tomlplusplus 3 REQUIRED)

add_library(my_core src/assistant.cpp src/responses.cpp src/workspace.cpp)
target_compile_features(my_core PUBLIC cxx_std_23)
set_target_properties(my_core PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(my_core PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(my_core PRIVATE CURL::libcurl nlohmann_json::nlohmann_json tomlplusplus::tomlplusplus)

add_executable(my src/main.cpp)
target_link_libraries(my PRIVATE my_core)

include(CTest)
if(BUILD_TESTING)
    add_executable(my_tests tests/assistant.cpp)
    target_include_directories(my_tests PRIVATE src)
    target_link_libraries(my_tests PRIVATE my_core)
    add_test(NAME assistant COMMAND my_tests)
endif()
