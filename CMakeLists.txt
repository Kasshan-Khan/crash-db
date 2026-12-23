cmake_minimum_required(VERSION 3.25)
project(crash-db LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(SANITIZE "Check for memory errors and undefined behaviour" OFF)
if(SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

add_library(crashdb src/disk.cpp src/log.cpp src/pager.cpp src/btree.cpp src/sql.cpp src/database.cpp)
target_include_directories(crashdb PUBLIC src)
target_compile_options(crashdb PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion
                                       -Wno-missing-field-initializers)

# The web page's copy of the engine. See the README for the command.
if(EMSCRIPTEN)
  target_compile_options(crashdb PUBLIC -fwasm-exceptions)
  add_executable(engine tools/web.cpp)
  target_link_libraries(engine PRIVATE crashdb)
  target_link_options(engine PRIVATE -fwasm-exceptions -sMODULARIZE -sEXPORT_ES6 -sENVIRONMENT=web,node
                      -sALLOW_MEMORY_GROWTH -sEXPORTED_RUNTIME_METHODS=ccall)
  set_target_properties(engine PROPERTIES SUFFIX .mjs RUNTIME_OUTPUT_DIRECTORY
                                          ${PROJECT_SOURCE_DIR}/web/engine)
  return()
endif()

add_executable(shell tools/shell.cpp)
target_link_libraries(shell PRIVATE crashdb)

enable_testing()
foreach(name storage sql crash)
  add_executable(${name}_test tests/${name}_test.cpp)
  target_link_libraries(${name}_test PRIVATE crashdb)
  add_test(NAME ${name} COMMAND ${name}_test)
endforeach()
