cmake_minimum_required(VERSION 3.16)
project(c-dshnc C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if (NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif ()


find_package(PkgConfig QUIET)
if (PkgConfig_FOUND)
  pkg_check_modules(UV IMPORTED_TARGET libuv)
endif ()
if (NOT UV_FOUND)
  find_path(UV_INCLUDE_DIR uv.h REQUIRED)
  find_library(UV_LIBRARY NAMES uv libuv REQUIRED)
endif ()

if (PkgConfig_FOUND)
  pkg_check_modules(YAML IMPORTED_TARGET yaml-0.1)
  pkg_check_modules(CURL IMPORTED_TARGET libcurl)
endif ()
if (CURL_FOUND AND TARGET PkgConfig::CURL)
  set(CURL_TARGET PkgConfig::CURL)
else ()
  find_path(CURL_INCLUDE_DIR curl/curl.h REQUIRED)
  find_library(CURL_LIBRARY NAMES curl REQUIRED)
  set(CURL_TARGET ${CURL_LIBRARY})
  set(CURL_NEEDS_INCLUDE 1)
endif ()
if (YAML_FOUND AND TARGET PkgConfig::YAML)
  set(YAML_TARGET PkgConfig::YAML)
else ()
  find_path(YAML_INCLUDE_DIR yaml.h REQUIRED)
  find_library(YAML_LIBRARY NAMES yaml REQUIRED)
  set(YAML_TARGET ${YAML_LIBRARY})
  set(YAML_NEEDS_INCLUDE 1)
endif ()

add_executable(c-dshnc
  src/main.c
  src/http.c
  src/rpc.c
  src/json.c
  src/config.c
  src/optparse_impl.c
  src/log.c
  src/mem.c
  src/arena.c
  src/curl_uv.c
  src/proto.c
  src/connect.c
  src/sha256.c
  src/backing.c
)
if (CURL_NEEDS_INCLUDE)
  target_include_directories(c-dshnc PRIVATE ${CURL_INCLUDE_DIR})
endif ()
target_include_directories(c-dshnc PRIVATE third_party)
if (YAML_NEEDS_INCLUDE)
  target_include_directories(c-dshnc PRIVATE ${YAML_INCLUDE_DIR})
endif ()
target_link_libraries(c-dshnc PRIVATE ${YAML_TARGET} ${CURL_TARGET})

if (UV_FOUND AND TARGET PkgConfig::UV)
  target_link_libraries(c-dshnc PRIVATE PkgConfig::UV)
else ()
  target_include_directories(c-dshnc PRIVATE ${UV_INCLUDE_DIR})
  target_link_libraries(c-dshnc PRIVATE ${UV_LIBRARY})
endif ()

if (WIN32)
  target_link_libraries(c-dshnc PRIVATE ws2_32 iphlpapi userenv)
endif ()

install(TARGETS c-dshnc RUNTIME DESTINATION bin)

enable_testing()
find_program(NODE_EXECUTABLE node)
if (NODE_EXECUTABLE)
  add_test(
    NAME control
    COMMAND ${CMAKE_COMMAND} -E env CDSHNC_BIN=$<TARGET_FILE:c-dshnc>
            ${NODE_EXECUTABLE} --test ${CMAKE_CURRENT_SOURCE_DIR}/tests/
  )
endif ()
