cmake_minimum_required(VERSION 3.24)
project(SC411Demo LANGUAGES CXX)

set(BUILD_TESTING OFF CACHE BOOL "")
add_subdirectory(../.. sc411-sdk)

add_executable(sc411_demo WIN32 main.cpp http_server.cpp)
target_include_directories(sc411_demo PRIVATE
  "${SC411_MQTT_SDK_CJSON_ROOT}"
  "${SC411_MQTT_SDK_CJSON_ROOT}/include/cjson"
  "${CMAKE_CURRENT_BINARY_DIR}/sc411-sdk/generated-cjson")
target_link_libraries(sc411_demo PRIVATE
  SC411MQTTSDK::sc411_mqtt_sdk sc411_cjson ws2_32 comdlg32 shell32 ole32)
target_compile_definitions(sc411_demo PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

