#!/usr/bin/env bash
# Runs the autolink vs ROS 2 (Humble, rmw_cyclonedds_cpp) benchmark matrix.
#
# Run it INSIDE the (preferably isolated) autonomy docker container after
# build_in_container.sh:
#
#   BUILD=/tmp/bench_build RESULTS=/workspace/autonomy/src/autonomy/autolink/docs/autolink_vs_ros/data \
#   REPS=3 bash run_benchmark.sh            # full run
#   QUICK=1 REPS=1 bash run_benchmark.sh    # smoke test
#
# Matrix (label x mode):
#   autolink   inproc (--role=both)   xproc (server + client process)
#   ros2       inproc                 xproc
#   ros2_ipc   inproc only (rclcpp intra-process communication)
#
# Output: $RESULTS/<label>_<mode>_r<rep>.json
set -uo pipefail

BUILD="${BUILD:-/tmp/bench_build}"
RESULTS="${RESULTS:-$BUILD/results}"
REPS="${REPS:-3}"
QUICK_FLAG=""
[[ "${QUICK:-0}" == "1" ]] && QUICK_FLAG="--quick"
ONLY="${ONLY:-}"            # optional comma separated section filter
ONLY_FLAG=""
[[ -n "$ONLY" ]] && ONLY_FLAG="--only=$ONLY"

AUTOLINK_BIN="$BUILD/autolink_bench"
ROS2_BIN="$BUILD/ros2_ws/install/autolink_bench_ros2/lib/autolink_bench_ros2/ros2_bench"

mkdir -p "$RESULTS"

# ROS 2 environment. A private DDS domain + loopback only keeps the run free
# from any other ROS 2 participant on the same network.
set +u
source /opt/ros/humble/setup.bash
source "$BUILD/ros2_ws/install/setup.bash"
set -u
export ROS_DOMAIN_ID="${ROS_DOMAIN_ID:-77}"
export ROS_LOCALHOST_ONLY=1
export RMW_IMPLEMENTATION="${RMW_IMPLEMENTATION:-rmw_cyclonedds_cpp}"
LABELS="${LABELS:-autolink,ros2,ros2_ipc}"

# Stops stray benchmark processes and wipes all System V / POSIX shared memory
# so that no stale autolink topology/segments or Fast DDS ports from an earlier
# run can influence the next one.  Only safe in a container with a private IPC
# namespace (docker run --ipc=private), never on a machine running other
# autolink / ROS 2 programs.
cleanup() {
  pkill -x autolink_bench 2>/dev/null
  pkill -x ros2_bench 2>/dev/null
  sleep 2
  ipcrm --all=shm 2>/dev/null; ipcrm --all=sem 2>/dev/null; ipcrm --all=msg 2>/dev/null
  rm -f /dev/shm/fastrtps_* /dev/shm/sem.fastrtps_* /dev/shm/cyclonedds_* 2>/dev/null
  sleep 1
}
trap cleanup EXIT
cleanup

# The many-client sections create (and never destroy) up to 16 client nodes.
# Each autolink client owns SHM segments, so they run in their own process and
# cannot starve the following sections.
PART_MAIN="pubsub_latency,pubsub_throughput,service_latency,action_latency,action_deferred,action_feedback,action_cancel,param_latency,coldstart,serialization"
PART_SVC="service_throughput"
PART_ACT="action_throughput"

# run_part <bin> <label> <mode> <rep> <part> <sections> [extra args...]
run_part() {
  local bin="$1" label="$2" mode="$3" rep="$4" part="$5" sections="$6"; shift 6
  local base="$RESULTS/${label}_${mode}_r${rep}"
  local out="${base}.${part}.json"
  if [[ -n "$ONLY" ]]; then   # honour an explicit filter
    sections=$(comm -12 <(tr ',' '\n' <<<"$sections" | sort) <(tr ',' '\n' <<<"$ONLY" | sort) | paste -sd, -)
    [[ -z "$sections" ]] && return 0
  fi
  local common=(--label="$label" --mode="$mode" --out="$out" --only="$sections" $QUICK_FLAG "$@")
  if [[ "$mode" == "inproc" ]]; then
    timeout 1800 "$bin" --role=both "${common[@]}" 2>"${base}.${part}.log"
  else
    "$bin" --role=server "$@" 2>"${base}.${part}.server.log" &
    local srv=$!
    sleep 2
    timeout 1800 "$bin" --role=client "${common[@]}" 2>"${base}.${part}.log"
    sleep 1
    kill "$srv" 2>/dev/null; wait "$srv" 2>/dev/null
  fi
  cleanup
  [[ -s "$out" ]] || echo "!!! no result for $label/$mode/rep$rep/$part"
}

# run_one <bin> <label> <mode> <rep> [extra args...]
run_one() {
  local bin="$1" label="$2" mode="$3" rep="$4"; shift 4
  echo "=== $label / $mode / rep $rep"
  run_part "$bin" "$label" "$mode" "$rep" main "$PART_MAIN" "$@"
  run_part "$bin" "$label" "$mode" "$rep" svc  "$PART_SVC"  "$@"
  run_part "$bin" "$label" "$mode" "$rep" act  "$PART_ACT"  "$@"
  python3 - "$RESULTS/${label}_${mode}_r${rep}" <<'EOF'
import json, os, sys
base = sys.argv[1]
merged = {}
for part in ("main", "svc", "act"):
    p = "%s.%s.json" % (base, part)
    if not os.path.exists(p):
        continue
    with open(p) as f:
        d = json.load(f)
    for k, v in d.items():
        if k == "rss_kb" and k in merged:
            continue
        merged[k] = v
    os.remove(p)
with open(base + ".json", "w") as f:
    json.dump(merged, f)
EOF
}

want() { [[ ",$LABELS," == *",$1,"* ]]; }

for rep in $(seq 1 "$REPS"); do
  want autolink && run_one "$AUTOLINK_BIN" autolink inproc "$rep"
  want ros2     && run_one "$ROS2_BIN"     ros2     inproc "$rep"
  want ros2_ipc && run_one "$ROS2_BIN"     ros2_ipc inproc "$rep" --ipc
  want autolink && run_one "$AUTOLINK_BIN" autolink xproc  "$rep"
  want ros2     && run_one "$ROS2_BIN"     ros2     xproc  "$rep"
done
echo "results in $RESULTS"
