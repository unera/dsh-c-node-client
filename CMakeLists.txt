cmake_minimum_required(VERSION 3.16)
project(c-dshnc VERSION 0.1.3 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if (NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif ()


option(CDSHNC_STATIC "Link dependencies statically (Windows MinGW)" OFF)

if (CDSHNC_STATIC)
  set(CMAKE_FIND_LIBRARY_SUFFIXES .a)
  find_path(UV_INCLUDE_DIR uv.h REQUIRED)
  find_library(UV_LIBRARY NAMES uv libuv REQUIRED)
  set(UV_TARGET ${UV_LIBRARY})
  set(UV_NEEDS_INCLUDE 1)
  find_path(CURL_INCLUDE_DIR curl/curl.h REQUIRED)
  find_library(CURL_LIBRARY NAMES curl libcurl REQUIRED)
  set(CURL_TARGET ${CURL_LIBRARY})
  set(CURL_NEEDS_INCLUDE 1)
  if (CDSHNC_YAML_STATIC_DIR)
    find_library(YAML_LIBRARY NAMES libyaml yaml PATHS "${CDSHNC_YAML_STATIC_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
    set(YAML_STATIC_INCLUDE_DIR "${CDSHNC_YAML_STATIC_DIR}/include")
  else ()
    find_path(YAML_INCLUDE_DIR yaml.h REQUIRED)
    find_library(YAML_LIBRARY NAMES yaml libyaml REQUIRED)
    set(YAML_NEEDS_INCLUDE 1)
  endif ()
  set(YAML_TARGET ${YAML_LIBRARY})
  if (WIN32)
    set(_static_deps ssl crypto z ssh2 wldap32 bcrypt crypt32 secur32 ws2_32
                     brotlidec brotlicommon zstd nghttp2 ngtcp2_crypto_ossl ngtcp2
                     nghttp3 psl unistring iconv idn2 gdi32 psapi user32 advapi32
                     iphlpapi userenv dbghelp ole32 shell32 synchronization)
    set(CDSHNC_EXTRA_LIBS -Wl,--start-group)
    foreach (dep ${_static_deps})
      find_library(DEP_${dep} NAMES ${dep} REQUIRED)
      list(APPEND CDSHNC_EXTRA_LIBS ${DEP_${dep}})
    endforeach ()
    list(APPEND CDSHNC_EXTRA_LIBS -Wl,--end-group)
  endif ()
else ()
find_package(PkgConfig QUIET)
if (PkgConfig_FOUND)
  pkg_check_modules(UV IMPORTED_TARGET libuv)
  pkg_check_modules(YAML IMPORTED_TARGET yaml-0.1)
  pkg_check_modules(CURL IMPORTED_TARGET libcurl)
endif ()
find_package(libuv CONFIG QUIET)
find_package(CURL CONFIG QUIET)
find_package(yaml CONFIG QUIET)

set(UV_TARGET "")
if (TARGET PkgConfig::UV)
  set(UV_TARGET PkgConfig::UV)
elseif (TARGET libuv::uv_a)
  set(UV_TARGET libuv::uv_a)
elseif (TARGET libuv::uv)
  set(UV_TARGET libuv::uv)
elseif (TARGET uv)
  set(UV_TARGET uv)
elseif (TARGET uv_a)
  set(UV_TARGET uv_a)
else ()
  find_path(UV_INCLUDE_DIR uv.h REQUIRED)
  find_library(UV_LIBRARY NAMES uv libuv uv_a libuv_a REQUIRED)
  set(UV_TARGET ${UV_LIBRARY})
  set(UV_NEEDS_INCLUDE 1)
endif ()

if (TARGET CURL::libcurl)
  set(CURL_TARGET CURL::libcurl)
elseif (TARGET PkgConfig::CURL)
  set(CURL_TARGET PkgConfig::CURL)
elseif (TARGET unofficial::curl::libcurl)
  set(CURL_TARGET unofficial::curl::libcurl)
else ()
  find_path(CURL_INCLUDE_DIR curl/curl.h REQUIRED)
  find_library(CURL_LIBRARY NAMES curl libcurl REQUIRED)
  set(CURL_TARGET ${CURL_LIBRARY})
  set(CURL_NEEDS_INCLUDE 1)
endif ()
if (FALSE)
  find_library(YAML_LIBRARY_OVERRIDE NAMES libyaml yaml PATHS "${CDSHNC_YAML_STATIC_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
  set(YAML_TARGET ${YAML_LIBRARY_OVERRIDE})
  set(YAML_STATIC_INCLUDE_DIR "${CDSHNC_YAML_STATIC_DIR}/include")
elseif (TARGET yaml)
  set(YAML_TARGET yaml)
elseif (TARGET yaml::yaml)
  set(YAML_TARGET yaml::yaml)
elseif (TARGET PkgConfig::YAML)
  set(YAML_TARGET PkgConfig::YAML)
else ()
  find_path(YAML_INCLUDE_DIR yaml.h REQUIRED)
  find_library(YAML_LIBRARY NAMES yaml REQUIRED)
  set(YAML_TARGET ${YAML_LIBRARY})
  set(YAML_NEEDS_INCLUDE 1)
endif ()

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
  src/port.c
)
if (CURL_NEEDS_INCLUDE)
  target_include_directories(c-dshnc PRIVATE ${CURL_INCLUDE_DIR})
endif ()
if (UV_NEEDS_INCLUDE)
  target_include_directories(c-dshnc PRIVATE ${UV_INCLUDE_DIR})
endif ()
target_include_directories(c-dshnc PRIVATE third_party)
if (NOT DEFINED CDSHNC_VERSION)
  set(CDSHNC_VERSION "${PROJECT_VERSION}")
endif ()
target_compile_definitions(c-dshnc PRIVATE CDSHNC_VERSION="${CDSHNC_VERSION}")
if (CDSHNC_STATIC)
  target_compile_definitions(c-dshnc PRIVATE CURL_STATICLIB YAML_DECLARE_STATIC)
endif ()
if (YAML_NEEDS_INCLUDE)
  target_include_directories(c-dshnc PRIVATE ${YAML_INCLUDE_DIR})
endif ()
if (YAML_STATIC_INCLUDE_DIR)
  target_include_directories(c-dshnc PRIVATE ${YAML_STATIC_INCLUDE_DIR})
endif ()
target_link_libraries(c-dshnc PRIVATE ${YAML_TARGET} ${CURL_TARGET})

target_link_libraries(c-dshnc PRIVATE ${UV_TARGET})
if (CDSHNC_EXTRA_LIBS)
  target_link_libraries(c-dshnc PRIVATE ${CDSHNC_EXTRA_LIBS})
endif ()
# VS generator: make sure every source sees the dependency include dirs
foreach (dep ${CURL_TARGET} ${UV_TARGET} ${YAML_TARGET})
  if (TARGET ${dep})
    get_target_property(dep_inc ${dep} INTERFACE_INCLUDE_DIRECTORIES)
    if (dep_inc)
      target_include_directories(c-dshnc PRIVATE ${dep_inc})
    endif ()
  endif ()
endforeach ()
if (DEFINED VCPKG_TARGET_TRIPLET AND DEFINED CMAKE_BINARY_DIR)
  if (EXISTS "${CMAKE_BINARY_DIR}/vcpkg_installed/${VCPKG_TARGET_TRIPLET}/include")
    target_include_directories(c-dshnc PRIVATE "${CMAKE_BINARY_DIR}/vcpkg_installed/${VCPKG_TARGET_TRIPLET}/include")
  endif ()
endif ()

if (WIN32)
  target_link_libraries(c-dshnc PRIVATE ws2_32 iphlpapi userenv psapi crypt32 wldap32 normaliz advapi32 user32 bcrypt secur32)
  set_target_properties(c-dshnc PROPERTIES OUTPUT_NAME "c-dshnc")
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
