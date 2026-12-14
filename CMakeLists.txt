cmake_minimum_required(VERSION 3.24)

project(SC411MQTTSDK VERSION 0.2.0 LANGUAGES C CXX)

option(SC411_MQTT_SDK_BUILD_TESTS "Build the native smoke test when present" ON)
option(SC411_MQTT_SDK_USE_LOCAL_DEPS "Use explicitly supplied local dependency artifacts" OFF)
set(SC411_MQTT_SDK_NATIVE_SMOKE_MOSQUITTO "" CACHE FILEPATH
  "Local mosquitto executable used by the isolated native smoke test")
set(SC411_MQTT_SDK_NATIVE_SMOKE_OPENSSL "" CACHE FILEPATH
  "OpenSSL executable used to issue disposable TLS test certificates")

set(SC411_MQTT_SDK_MOSQUITTO_ROOT "" CACHE PATH "Mosquitto source/install root")
set(SC411_MQTT_SDK_MOSQUITTO_LIBRARY "" CACHE FILEPATH "Mosquitto library override")
set(SC411_MQTT_SDK_MOSQUITTO_COMMON_LIBRARY "" CACHE FILEPATH
  "Mosquitto common library override (required by some static builds)")
set(SC411_MQTT_SDK_SQLITE_ROOT "" CACHE PATH "SQLite amalgamation root")
set(SC411_MQTT_SDK_CJSON_ROOT "" CACHE PATH "cJSON source/install root")
set(SC411_MQTT_SDK_CJSON_LIBRARY "" CACHE FILEPATH "cJSON library override")
set(SC411_MQTT_SDK_OPENSSL_ROOT "" CACHE PATH "OpenSSL install root")
set(SC411_MQTT_SDK_OPENSSL_INCLUDE_DIR "" CACHE PATH "OpenSSL headers override")

if(NOT SC411_MQTT_SDK_USE_LOCAL_DEPS)
  message(FATAL_ERROR
    "This standalone SDK requires explicit dependency provenance. "
    "Configure with -DSC411_MQTT_SDK_USE_LOCAL_DEPS=ON and pass the four *_ROOT paths.")
endif()

if(NOT SC411_MQTT_SDK_OPENSSL_INCLUDE_DIR)
  set(SC411_MQTT_SDK_OPENSSL_INCLUDE_DIR "${SC411_MQTT_SDK_OPENSSL_ROOT}/include")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)

function(sc411_import_library target path)
  if(NOT EXISTS "${path}")
    message(FATAL_ERROR "Missing dependency library for ${target}: ${path}")
  endif()
  add_library(${target} UNKNOWN IMPORTED GLOBAL)
  set_target_properties(${target} PROPERTIES IMPORTED_LOCATION "${path}")
endfunction()

if(EXISTS "${SC411_MQTT_SDK_MOSQUITTO_ROOT}/include/mosquitto.h")
  set(SC411_MQTT_SDK_MOSQUITTO_INCLUDE_DIR "${SC411_MQTT_SDK_MOSQUITTO_ROOT}/include")
elseif(EXISTS "${SC411_MQTT_SDK_MOSQUITTO_ROOT}/mosquitto.h")
  set(SC411_MQTT_SDK_MOSQUITTO_INCLUDE_DIR "${SC411_MQTT_SDK_MOSQUITTO_ROOT}")
else()
  message(FATAL_ERROR "Mosquitto headers not found under SC411_MQTT_SDK_MOSQUITTO_ROOT")
endif()
if(NOT EXISTS "${SC411_MQTT_SDK_CJSON_ROOT}/cJSON.h" AND
   NOT EXISTS "${SC411_MQTT_SDK_CJSON_ROOT}/include/cjson/cJSON.h")
  message(FATAL_ERROR "cJSON headers not found under SC411_MQTT_SDK_CJSON_ROOT")
endif()

if(EXISTS "${SC411_MQTT_SDK_CJSON_ROOT}/cJSON.h")
  set(SC411_MQTT_SDK_CJSON_HEADER "${SC411_MQTT_SDK_CJSON_ROOT}/cJSON.h")
else()
  set(SC411_MQTT_SDK_CJSON_HEADER "${SC411_MQTT_SDK_CJSON_ROOT}/include/cjson/cJSON.h")
endif()
set(_cjson_compat_dir "${CMAKE_CURRENT_BINARY_DIR}/generated-cjson/cjson")
file(MAKE_DIRECTORY "${_cjson_compat_dir}")
configure_file(cmake/cjson/cJSON.h.in "${_cjson_compat_dir}/cJSON.h" @ONLY)
if(NOT EXISTS "${SC411_MQTT_SDK_SQLITE_ROOT}/sqlite3.h" OR
   NOT EXISTS "${SC411_MQTT_SDK_SQLITE_ROOT}/sqlite3.c")
  message(FATAL_ERROR "SQLite amalgamation (sqlite3.h/sqlite3.c) not found under SC411_MQTT_SDK_SQLITE_ROOT")
endif()

function(sc411_find_dep_library out_var root override label required)
  if(override)
    set(${out_var} "${override}" PARENT_SCOPE)
    return()
  endif()
  set(_patterns)
  foreach(_rel IN LISTS ARGN)
    list(APPEND _patterns "${root}/${_rel}")
  endforeach()
  file(GLOB _matches ${_patterns})
  list(LENGTH _matches _count)
  if(_count GREATER 0)
    list(GET _matches 0 _first)
    set(${out_var} "${_first}" PARENT_SCOPE)
  elseif(required)
    message(FATAL_ERROR "${label} not found under ${root}")
  endif()
endfunction()

sc411_find_dep_library(_mosquitto_lib "${SC411_MQTT_SDK_MOSQUITTO_ROOT}"
  "${SC411_MQTT_SDK_MOSQUITTO_LIBRARY}" "Mosquitto library" TRUE
  lib/mosquitto.lib lib/libmosquitto.lib mosquitto.lib libmosquitto.lib
  lib/libmosquitto.so lib64/libmosquitto.so lib/libmosquitto.dylib lib/libmosquitto.a lib64/libmosquitto.a)

sc411_find_dep_library(SC411_MQTT_SDK_MOSQUITTO_COMMON_LIBRARY "${SC411_MQTT_SDK_MOSQUITTO_ROOT}"
  "${SC411_MQTT_SDK_MOSQUITTO_COMMON_LIBRARY}" "Mosquitto common library" FALSE
  libcommon/mosquitto_common.lib lib/mosquitto_common.lib
  lib/libmosquitto_common.so lib64/libmosquitto_common.so lib/libmosquitto_common.dylib
  lib/libmosquitto_common.a lib64/libmosquitto_common.a)

sc411_find_dep_library(_cjson_lib "${SC411_MQTT_SDK_CJSON_ROOT}"
  "${SC411_MQTT_SDK_CJSON_LIBRARY}" "cJSON library" TRUE
  cjson.lib libcjson.lib lib/cjson.lib lib/libcjson.lib
  lib/libcjson.so lib64/libcjson.so lib/libcjson.dylib lib/libcjson.a lib64/libcjson.a)

sc411_find_dep_library(_openssl_crypto_lib "${SC411_MQTT_SDK_OPENSSL_ROOT}"
  "" "OpenSSL Crypto library" TRUE
  lib/libcrypto.lib lib64/libcrypto.lib lib/x64/Release/libcrypto.lib libcrypto.lib
  lib/libcrypto.so lib64/libcrypto.so lib/libcrypto.dylib lib/libcrypto.a lib64/libcrypto.a)

sc411_find_dep_library(_openssl_ssl_lib "${SC411_MQTT_SDK_OPENSSL_ROOT}"
  "" "OpenSSL SSL library" TRUE
  lib/libssl.lib lib64/libssl.lib lib/x64/Release/libssl.lib libssl.lib
  lib/libssl.so lib64/libssl.so lib/libssl.dylib lib/libssl.a lib64/libssl.a)

sc411_import_library(sc411_mosquitto "${_mosquitto_lib}")
if(SC411_MQTT_SDK_MOSQUITTO_COMMON_LIBRARY)
  sc411_import_library(sc411_mosquitto_common "${SC411_MQTT_SDK_MOSQUITTO_COMMON_LIBRARY}")
endif()
sc411_import_library(sc411_cjson "${_cjson_lib}")
sc411_import_library(sc411_openssl_crypto "${_openssl_crypto_lib}")
sc411_import_library(sc411_openssl_ssl "${_openssl_ssl_lib}")

add_library(sc411_sqlite STATIC "${SC411_MQTT_SDK_SQLITE_ROOT}/sqlite3.c")
target_include_directories(sc411_sqlite PUBLIC "${SC411_MQTT_SDK_SQLITE_ROOT}")
set_target_properties(sc411_sqlite PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(sc411_mqtt_sdk STATIC src/client.cpp src/put_listener.cpp src/storage.cpp)
add_library(SC411MQTTSDK::sc411_mqtt_sdk ALIAS sc411_mqtt_sdk)

target_compile_features(sc411_mqtt_sdk PUBLIC cxx_std_20)
target_include_directories(sc411_mqtt_sdk
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    "${SC411_MQTT_SDK_MOSQUITTO_INCLUDE_DIR}"
    "${SC411_MQTT_SDK_CJSON_ROOT}"
    "${SC411_MQTT_SDK_CJSON_ROOT}/include"
    "${SC411_MQTT_SDK_CJSON_ROOT}/include/cjson"
    "${CMAKE_CURRENT_BINARY_DIR}/generated-cjson"
    "${SC411_MQTT_SDK_OPENSSL_INCLUDE_DIR}"
    "${SC411_MQTT_SDK_SQLITE_ROOT}")
if(NOT WIN32)
  find_package(Threads REQUIRED)
endif()
target_link_libraries(sc411_mqtt_sdk PRIVATE
  sc411_mosquitto sc411_cjson sc411_sqlite sc411_openssl_ssl sc411_openssl_crypto
  $<$<PLATFORM_ID:Windows>:ws2_32>
  $<$<NOT:$<PLATFORM_ID:Windows>>:Threads::Threads>
  $<$<NOT:$<PLATFORM_ID:Windows>>:${CMAKE_DL_LIBS}>)
if(TARGET sc411_mosquitto_common)
  target_link_libraries(sc411_mqtt_sdk PRIVATE sc411_mosquitto_common)
endif()

include(CTest)
if(BUILD_TESTING AND SC411_MQTT_SDK_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/native_smoke.cpp")
  add_executable(sc411_mqtt_sdk_native_smoke tests/native_smoke.cpp)
  target_link_libraries(sc411_mqtt_sdk_native_smoke PRIVATE SC411MQTTSDK::sc411_mqtt_sdk)
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND AND
     EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_native_smoke.py" AND
     SC411_MQTT_SDK_NATIVE_SMOKE_MOSQUITTO AND
     EXISTS "${SC411_MQTT_SDK_NATIVE_SMOKE_MOSQUITTO}")
    set(_sc411_smoke_args
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_native_smoke.py"
      --exe $<TARGET_FILE:sc411_mqtt_sdk_native_smoke>
      --mosquitto "${SC411_MQTT_SDK_NATIVE_SMOKE_MOSQUITTO}")
    foreach(case IN ITEMS success protocol dual-push aws-s3 general)
      add_test(NAME sc411_cpp_${case}
        COMMAND ${Python3_EXECUTABLE} ${_sc411_smoke_args} --scenario ${case})
      set_tests_properties(sc411_cpp_${case} PROPERTIES TIMEOUT 25)
    endforeach()
    if(EXISTS "${SC411_MQTT_SDK_NATIVE_SMOKE_OPENSSL}")
      foreach(case IN ITEMS success bad-ca bad-hostname https-s3)
        add_test(NAME sc411_cpp_tls_${case} COMMAND ${Python3_EXECUTABLE}
          ${_sc411_smoke_args} --openssl "${SC411_MQTT_SDK_NATIVE_SMOKE_OPENSSL}" --scenario ${case})
        set_tests_properties(sc411_cpp_tls_${case} PROPERTIES TIMEOUT 25)
      endforeach()
    endif()
  endif()
endif()

install(TARGETS sc411_mqtt_sdk
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
