cmake_minimum_required(VERSION 3.8)
project(autolink_bench_ros2)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG")

# Directory containing bench_common.hpp (shared with the autolink back-end).
set(BENCH_COMMON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../common"
    CACHE PATH "directory with bench_common.hpp")

find_package(ament_cmake REQUIRED)
find_package(rclcpp REQUIRED)
find_package(rclcpp_action REQUIRED)
find_package(autolink_bench_interfaces REQUIRED)

add_executable(ros2_bench ros2_bench.cpp)
target_include_directories(ros2_bench PRIVATE ${BENCH_COMMON_DIR})
ament_target_dependencies(ros2_bench rclcpp rclcpp_action autolink_bench_interfaces)
target_link_libraries(ros2_bench pthread)

install(TARGETS ros2_bench DESTINATION lib/${PROJECT_NAME})
ament_package()
