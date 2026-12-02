cmake_minimum_required(VERSION 3.8)
project(autolink_bench_interfaces)

find_package(ament_cmake REQUIRED)
find_package(rosidl_default_generators REQUIRED)

rosidl_generate_interfaces(${PROJECT_NAME}
  "msg/Blob.msg"
  "srv/Echo.srv"
  "action/Echo.action"
)

ament_export_dependencies(rosidl_default_runtime)
ament_package()
