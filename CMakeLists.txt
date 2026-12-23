cmake_minimum_required(VERSION 3.28)
project(collimate LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(COLLIMATE_SANITIZE "Build with ASan + UBSan" OFF)
option(COLLIMATE_FUZZ "Build libFuzzer targets (needs Clang with libFuzzer)" OFF)

include(cmake/probes.cmake)

add_library(collimate INTERFACE)
target_include_directories(collimate INTERFACE ${PROJECT_SOURCE_DIR}/include)
target_compile_options(collimate INTERFACE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)

if(COLLIMATE_SANITIZE)
  target_compile_options(collimate INTERFACE -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  target_link_options(collimate INTERFACE -fsanitize=address,undefined)
endif()

enable_testing()

# Every tests/*_test.cpp is one executable and one CTest case.
file(GLOB COLLIMATE_TESTS CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/tests/*_test.cpp)
foreach(src IN LISTS COLLIMATE_TESTS)
  get_filename_component(name ${src} NAME_WE)
  add_executable(${name} ${src})
  target_link_libraries(${name} PRIVATE collimate)
  add_test(NAME ${name} COMMAND ${name} WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
endforeach()

# Every apps/*.cpp is one executable; apps/*_mac.cpp only on Apple.
file(GLOB COLLIMATE_APPS CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/apps/*.cpp)
foreach(src IN LISTS COLLIMATE_APPS)
  get_filename_component(name ${src} NAME_WE)
  if(name MATCHES "_mac$" AND NOT APPLE)
    continue()
  endif()
  add_executable(${name} ${src})
  target_link_libraries(${name} PRIVATE collimate)
endforeach()

# Every fuzz/*.cpp is one libFuzzer target.
if(COLLIMATE_FUZZ)
  file(GLOB COLLIMATE_FUZZERS CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/fuzz/*.cpp)
  foreach(src IN LISTS COLLIMATE_FUZZERS)
    get_filename_component(name ${src} NAME_WE)
    add_executable(${name} ${src})
    target_link_libraries(${name} PRIVATE collimate)
    target_compile_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all)
    target_link_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined)
  endforeach()
endif()
