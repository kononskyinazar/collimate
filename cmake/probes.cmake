include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "-std=c++23")
foreach(feature IN ITEMS __cpp_lib_expected __cpp_lib_byteswap)
  string(MAKE_C_IDENTIFIER "HAVE${feature}" var)
  check_cxx_source_compiles("
    #include <version>
    #if !defined(${feature})
    #error missing
    #endif
    int main() {}" ${var})
  if(NOT ${var})
    message(FATAL_ERROR "collimate needs ${feature} (C++23 standard library)")
  endif()
endforeach()
unset(CMAKE_REQUIRED_FLAGS)
