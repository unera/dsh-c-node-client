cmake_minimum_required(VERSION 3.16)
project(c-dshnc C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if (NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif ()

option(CDSHNC_TEST_API "Expose test-only methods of the control API" OFF)

find_package(PkgConfig QUIET)
if (PkgConfig_FOUND)
  pkg_check_modules(UV IMPORTED_TARGET libuv)
endif ()
if (NOT UV_FOUND)
  find_path(UV_INCLUDE_DIR uv.h REQUIRED)
  find_library(UV_LIBRARY NAMES uv libuv REQUIRED)
endif ()

add_executable(c-dshnc
  src/main.c
  src/http.c
  src/rpc.c
  src/json.c
)

if (UV_FOUND AND TARGET PkgConfig::UV)
  target_link_libraries(c-dshnc PRIVATE PkgConfig::UV)
else ()
  target_include_directories(c-dshnc PRIVATE ${UV_INCLUDE_DIR})
  target_link_libraries(c-dshnc PRIVATE ${UV_LIBRARY})
endif ()

if (CDSHNC_TEST_API)
  target_compile_definitions(c-dshnc PRIVATE CDSHNC_TEST_API=1)
endif ()

if (WIN32)
  target_link_libraries(c-dshnc PRIVATE ws2_32 iphlpapi userenv)
endif ()

install(TARGETS c-dshnc RUNTIME DESTINATION bin)

enable_testing()
find_program(NODE_EXECUTABLE node)
if (NODE_EXECUTABLE)
  add_test(
    NAME ipc
    COMMAND ${CMAKE_COMMAND} -E env CDSHNC_BIN=$<TARGET_FILE:c-dshnc>
            ${NODE_EXECUTABLE} --test ${CMAKE_CURRENT_SOURCE_DIR}/tests/ipc.test.mjs
  )
endif ()
