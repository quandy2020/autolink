# Copyright 2025 The Openbot Authors (duyongquan)
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

file(GLOB _bridge_srcs CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/bridge/*.cpp")
list(FILTER _bridge_srcs EXCLUDE REGEX "/bridge_main\\.cpp$")
list(APPEND _bridge_srcs
  "${CMAKE_CURRENT_SOURCE_DIR}/cli/proto_json.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cli/cmd_bridge.cpp")

find_package(Protobuf REQUIRED)
set(_fox_gen "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(GLOB _fox_protos CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/bridge/proto/*.proto")
set(_fox_srcs "")
foreach(_proto IN LISTS _fox_protos)
  get_filename_component(_name "${_proto}" NAME_WE)
  set(_cc "${_fox_gen}/${_name}.pb.cc")
  set(_h "${_fox_gen}/${_name}.pb.h")
  add_custom_command(
    OUTPUT "${_cc}" "${_h}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_fox_gen}"
    COMMAND ${Protobuf_PROTOC_EXECUTABLE}
      --cpp_out=${_fox_gen}
      -I "${CMAKE_CURRENT_SOURCE_DIR}/bridge/proto"
      -I ${Protobuf_INCLUDE_DIRS}
      "${_proto}"
    DEPENDS "${_proto}"
    VERBATIM)
  list(APPEND _fox_srcs "${_cc}")
endforeach()

add_library(autolink_websocket_bridge SHARED ${_bridge_srcs} ${_fox_srcs})
target_include_directories(autolink_websocket_bridge BEFORE PUBLIC
  "${AUTOLINK_ROOT_DIR}/thirdparty/CLI11/include"
  PRIVATE "${_fox_gen}")
target_link_libraries(autolink_websocket_bridge
  PUBLIC autolink
  PRIVATE civetweb nlohmann_json::nlohmann_json)

autocmake_binary(autolink_bridge
  SOURCES bridge/bridge_main.cpp
  DEPENDENCIES autolink_websocket_bridge)

if(AUTOLINK_BUILD_CLI)
  file(GLOB _cli CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/cli/*.cpp")
  list(FILTER _cli EXCLUDE REGEX "/(cmd_bridge|proto_json)\\.cpp$")
  file(GLOB_RECURSE _libs CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/recorder/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/monitor/*.cpp")
  list(FILTER _libs EXCLUDE REGEX "/main\\.cpp$")

  autocmake_binary(autolink_cli
    SOURCES main.cpp ${_cli} ${_libs}
    DEPENDENCIES autolink_websocket_bridge)
  set_target_properties(autolink_cli PROPERTIES OUTPUT_NAME autolink)
  find_package(ZLIB REQUIRED)
  target_link_libraries(autolink_cli PRIVATE
    pugixml::pugixml nlohmann_json::nlohmann_json ZLIB::ZLIB)

  find_package(Curses REQUIRED)
  if(TARGET Curses::Curses)
    target_link_libraries(autolink_cli PRIVATE Curses::Curses)
  else()
    target_include_directories(autolink_cli PRIVATE ${CURSES_INCLUDE_DIR})
    target_link_libraries(autolink_cli PRIVATE ${CURSES_LIBRARIES})
  endif()
endif()
