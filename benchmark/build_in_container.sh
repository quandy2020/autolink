#!/usr/bin/env bash
# Builds the autolink and ROS 2 benchmark executables.
#
# Run it INSIDE the autonomy docker image (it needs the built autolink library
# under $WS/build/autonomy and ROS 2 Humble under /opt/ros/humble).
#
#   WS=/workspace/autonomy OUT=/tmp/bench_build bash build_in_container.sh
set -euo pipefail

WS="${WS:-/workspace/autonomy}"
OUT="${OUT:-/tmp/bench_build}"
SRC="$WS/src/autonomy/autolink"
BUILD="${AUTOLINK_BUILD:-$WS/build/autonomy}"
GEN_INC="${AUTOLINK_GEN_INC:-$BUILD/autolink}"
LIB_DIR="${AUTOLINK_LIB_DIR:-$BUILD/lib}"
BENCH="$SRC/benchmark"
mkdir -p "$OUT"

echo "[build] autolink back-end"
g++ -std=c++17 -O2 -DNDEBUG -Wno-maybe-uninitialized \
  -I"$SRC" -I"$BENCH/common" -I"$GEN_INC/autolink" -I"$GEN_INC" \
  -I/usr/local/include \
  "$BENCH/autolink/autolink_bench.cpp" \
  -L"$LIB_DIR" -L/usr/local/lib -Wl,-rpath,"$LIB_DIR":/usr/local/lib \
  -lautolink /usr/local/lib/libprotobuf.so.3.19.4.0 \
  -lglog -lpthread -latomic -ldl \
  -o "$OUT/autolink_bench"

echo "[build] zero-copy bench (cross-process, Loan/Publish/Take vs protobuf SHM)"
g++ -std=c++17 -O2 -DNDEBUG -Wno-maybe-uninitialized \
  -I"$SRC" -I"$BENCH/common" -I"$GEN_INC/autolink" -I"$GEN_INC" \
  -I/usr/local/include \
  "$BENCH/autolink/zero_copy_bench.cpp" \
  -L"$LIB_DIR" -L/usr/local/lib -Wl,-rpath,"$LIB_DIR":/usr/local/lib \
  -lautolink /usr/local/lib/libprotobuf.so.3.19.4.0 \
  -lglog -lpthread -latomic -ldl \
  -o "$OUT/zero_copy_bench"

echo "[build] ROS 2 back-end"
ROS_WS="$OUT/ros2_ws"
rm -rf "$ROS_WS/src"
mkdir -p "$ROS_WS/src"
cp -r "$BENCH/ros2/interfaces" "$BENCH/ros2/ros2_bench" "$ROS_WS/src/"
(
  # A clean ROS environment: do not leak the autolink-side protobuf/libs.
  set +u
  source /opt/ros/humble/setup.bash
  set -u
  cd "$ROS_WS"
  colcon build --cmake-args -DCMAKE_BUILD_TYPE=Release \
    -DBENCH_COMMON_DIR="$BENCH/common" 2>&1 | tail -15
)
echo "[build] done: $OUT/autolink_bench, $ROS_WS/install/autolink_bench_ros2/lib/autolink_bench_ros2/ros2_bench"
