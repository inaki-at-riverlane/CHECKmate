cmake_minimum_required(VERSION 3.20.0)

project(CHECKmate)
set(LLVM_SUBPROJECT_TITLE "CHECKmate")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
  add_compile_options(/WX)
elseif(LLVM_COMPILER_IS_GCC_COMPATIBLE)
  add_compile_options(-Werror)
endif()

set(CHECKMATE_SOURCE_DIR ${PROJECT_SOURCE_DIR})
set(CHECKMATE_BINARY_DIR ${PROJECT_BINARY_DIR})

add_subdirectory(tools)
add_subdirectory(test)
