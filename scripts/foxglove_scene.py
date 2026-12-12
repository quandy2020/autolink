#!/usr/bin/env python3
"""Animated scene for a Foxglove recording.

A vehicle laps an oval inside a walled room. The map, lidar, point cloud,
path and markers describe the same room. Run this in the container while
``autolink bridge --protocol foxglove`` is already listening:

    python3 autolink/scripts/foxglove_scene.py
"""

import importlib.util
import math
import os
import struct
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
BUILD = REPO / "build"
LIB = str(BUILD / "lib")
if LIB not in os.environ.get("LD_LIBRARY_PATH", "").split(":"):
    os.environ["LD_LIBRARY_PATH"] = LIB + ":" + os.environ.get("LD_LIBRARY_PATH", "")
    os.execv(sys.executable, [sys.executable, *sys.argv])

sys.path[:0] = [
    str(BUILD / "python"),
    str(BUILD / "automsgs/proto/gen/python"),
]

import autolink
from automsgs.msgs.geometry_msgs.pose_array_pb2 import PoseArray
from automsgs.msgs.geometry_msgs.twist_pb2 import Twist
from automsgs.msgs.geometry_msgs.pose_stamped_pb2 import PoseStamped
from automsgs.msgs.map_msgs.occupancy_grid_pb2 import OccupancyGrid
from automsgs.msgs.nav_msgs.odometry_pb2 import Odometry
from automsgs.msgs.nav_msgs.path_pb2 import Path as NavPath
from automsgs.msgs.sensor_msgs.camera_info_pb2 import CameraInfo
from automsgs.msgs.sensor_msgs.image_pb2 import Image
from automsgs.msgs.sensor_msgs.joint_state_pb2 import JointState
from automsgs.msgs.sensor_msgs.laser_scan_pb2 import LaserScan
from automsgs.msgs.sensor_msgs.nav_sat_fix_pb2 import NavSatFix
from automsgs.msgs.sensor_msgs.point_cloud2_pb2 import PointCloud2
from automsgs.msgs.tf2_msgs.tf_message_pb2 import TFMessage
from automsgs.msgs.visualization_msgs.marker_array_pb2 import MarkerArray
from automsgs.msgs.visualization_msgs.marker_pb2 import Marker

_log_path = BUILD / "autolink/autolink/autolink/proto/log_pb2.py"
_spec = importlib.util.spec_from_file_location("autolink_log_pb2", _log_path)
_log_mod = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_log_mod)
Log = _log_mod.Log

WIDTH, HEIGHT, RESOLUTION = 80, 60, 0.25
BEAMS = 240
RANGE_MAX = 12.0
PERIOD = 18.0
RATE = 10.0
CENTER = (10.0, 7.5)
RADIUS = (5.6, 3.5)
OBSTACLES = ((1.2, 1.0, 2.2, 1.8), (16.4, 11.6, 2.4, 2.0))


def stamp(header, frame, now):
    header.stamp.sec = int(now)
    header.stamp.nanosec = int((now % 1.0) * 1e9)
    header.frame_id = frame


def yaw_quat(orientation, yaw):
    orientation.z = math.sin(yaw * 0.5)
    orientation.w = math.cos(yaw * 0.5)


def body_velocity(when):
    step = 0.05
    x0, y0, yaw0 = pose_at(when)
    x1, y1, yaw1 = pose_at(when + step)
    dx, dy = (x1 - x0) / step, (y1 - y0) / step
    cosine, sine = math.cos(yaw0), math.sin(yaw0)
    yaw_rate = math.atan2(math.sin(yaw1 - yaw0), math.cos(yaw1 - yaw0)) / step
    return cosine * dx + sine * dy, yaw_rate


def pose_at(when):
    phase = (when % PERIOD) / PERIOD * math.tau
    x = CENTER[0] + RADIUS[0] * math.cos(phase)
    y = CENTER[1] + RADIUS[1] * math.sin(phase)
    dx = -RADIUS[0] * math.sin(phase)
    dy = RADIUS[1] * math.cos(phase)
    return x, y, math.atan2(dy, dx)


def build_grid():
    cells = []
    for row in range(HEIGHT):
        for col in range(WIDTH):
            x, y = col * RESOLUTION, row * RESOLUTION
            wall = col < 1 or row < 1 or col >= WIDTH - 1 or row >= HEIGHT - 1
            blocked = wall or any(
                bx <= x <= bx + bw and by <= y <= by + bh
                for bx, by, bw, bh in OBSTACLES
            )
            cells.append(100 if blocked else 0)
    return cells


def occupied(cells, x, y):
    col = int(x / RESOLUTION)
    row = int(y / RESOLUTION)
    if col < 0 or row < 0 or col >= WIDTH or row >= HEIGHT:
        return True
    return cells[row * WIDTH + col] >= 50


def raycast(cells, x, y, bearing):
    step = RESOLUTION * 0.45
    distance = 0.0
    dx, dy = math.cos(bearing), math.sin(bearing)
    while distance < RANGE_MAX:
        distance += step
        if occupied(cells, x + dx * distance, y + dy * distance):
            return distance
    return RANGE_MAX


def fill_pose(pose, x, y, z, yaw):
    pose.position.x = x
    pose.position.y = y
    pose.position.z = z
    yaw_quat(pose.orientation, yaw)


def paint(now):
    width, height = 320, 180
    horizon = 76
    steer = math.sin(now * math.tau / PERIOD) * 28
    pixels = bytearray(width * height * 3)
    for row in range(height):
        if row < horizon:
            blend = row / horizon
            red, green, blue = int(70 + 90 * blend), int(140 + 70 * blend), 220
        else:
            red, green, blue = 52, 56, 60
        depth = 0 if row < horizon else (row - horizon) / (height - horizon)
        center = width / 2 + steer * (1.0 - depth)
        half = 6 + depth * 78
        offset = row * width * 3
        for col in range(width):
            pixel = offset + col * 3
            pixels[pixel : pixel + 3] = bytes((red, green, blue))
            if row >= horizon and half - 4 <= abs(col - center) <= half:
                pixels[pixel : pixel + 3] = b"\xe6\xe6\xe6"
    return width, height, bytes(pixels)


def main():
    cells = build_grid()
    autolink.init("foxglove_scene")
    node = autolink.Node("foxglove_scene")
    writers = {
        "/scan": node.create_writer("/scan", LaserScan, qos_depth=4),
        "/points": node.create_writer("/points", PointCloud2, qos_depth=4),
        "/image": node.create_writer("/image", Image, qos_depth=2),
        "/camera_info": node.create_writer("/camera_info", CameraInfo, qos_depth=2),
        "/map": node.create_writer("/map", OccupancyGrid, qos_depth=2),
        "/tf": node.create_writer("/tf", TFMessage, qos_depth=8),
        "/path": node.create_writer("/path", NavPath, qos_depth=2),
        "/poses": node.create_writer("/poses", PoseArray, qos_depth=2),
        "/pose": node.create_writer("/pose", PoseStamped, qos_depth=4),
        "/odom": node.create_writer("/odom", Odometry, qos_depth=4),
        "/cmd_vel": node.create_writer("/cmd_vel", Twist, qos_depth=4),
        "/markers": node.create_writer("/markers", MarkerArray, qos_depth=2),
        "/joint_states": node.create_writer("/joint_states", JointState, qos_depth=2),
        "/fix": node.create_writer("/fix", NavSatFix, qos_depth=2),
        "/autolink/rosout": node.create_writer("/autolink/rosout", Log, qos_depth=8),
    }
    started = time.time()
    tick = 0
    print("foxglove scene publishing at %.0f Hz, lap %.0fs" % (RATE, PERIOD), flush=True)
    while autolink.ok():
        now = time.time()
        x, y, yaw = pose_at(now)
        lx = x + 0.35 * math.cos(yaw)
        ly = y + 0.35 * math.sin(yaw)
        ranges = [raycast(cells, lx, ly, yaw + (i / (BEAMS - 1) - 0.5) * math.tau)
                  for i in range(BEAMS)]

        scan = LaserScan()
        stamp(scan.header, "laser", now)
        scan.angle_min = -math.pi
        scan.angle_max = math.pi
        scan.angle_increment = math.tau / (BEAMS - 1)
        scan.range_min = 0.15
        scan.range_max = RANGE_MAX
        scan.ranges.extend(ranges)
        scan.intensities.extend(1.0 - r / RANGE_MAX for r in ranges)

        cloud = PointCloud2()
        stamp(cloud.header, "map", now)
        points = bytearray()
        for index, distance in enumerate(ranges):
            bearing = yaw + (index / (BEAMS - 1) - 0.5) * math.tau
            px = lx + math.cos(bearing) * distance
            py = ly + math.sin(bearing) * distance
            for height in (0.15, 0.55, 0.95, 1.35):
                points += struct.pack("<fff", px, py, height)
        count = len(points) // 12
        cloud.height = 1
        cloud.width = count
        cloud.point_step = 12
        cloud.row_step = 12 * count
        cloud.is_dense = True
        for name, offset in (("x", 0), ("y", 4), ("z", 8)):
            field = cloud.fields.add()
            field.name = name
            field.offset = offset
            field.datatype = 7
            field.count = 1
        cloud.data = bytes(points)

        transforms = TFMessage()
        samples = (
            ("map", "base_link", x, y, 0.0, yaw),
            ("base_link", "laser", 0.35, 0.0, 0.25, 0.0),
            ("base_link", "camera", 0.45, 0.0, 0.55, 0.0),
        )
        for parent, child, tx, ty, tz, tyaw in samples:
            transform = transforms.transforms.add()
            stamp(transform.header, parent, now)
            transform.child_frame_id = child
            transform.transform.translation.x = tx
            transform.transform.translation.y = ty
            transform.transform.translation.z = tz
            yaw_quat(transform.transform.rotation, tyaw)

        path = NavPath()
        stamp(path.header, "map", now)
        for age in range(20, 0, -1):
            px, py, pyaw = pose_at(now - age * 0.2)
            pose = path.poses.add()
            stamp(pose.header, "map", now)
            fill_pose(pose.pose, px, py, 0.05, pyaw)

        poses = PoseArray()
        stamp(poses.header, "map", now)
        for ahead in range(1, 7):
            px, py, pyaw = pose_at(now + ahead * PERIOD / 12)
            fill_pose(poses.poses.add(), px, py, 0.05, pyaw)

        pose = PoseStamped()
        stamp(pose.header, "map", now)
        fill_pose(pose.pose, x, y, 0.0, yaw)

        speed, yaw_rate = body_velocity(now)
        odom = Odometry()
        stamp(odom.header, "map", now)
        odom.child_frame_id = "base_link"
        stamp(odom.pose.pose.header, "map", now)
        fill_pose(odom.pose.pose.pose, x, y, 0.0, yaw)
        odom.twist.twist.linear.x = speed
        odom.twist.twist.angular.z = yaw_rate
        command = Twist()
        command.linear.x = speed
        command.angular.z = yaw_rate

        grid = OccupancyGrid()
        stamp(grid.header, "map", now)
        grid.info.resolution = RESOLUTION
        grid.info.width = WIDTH
        grid.info.height = HEIGHT
        grid.info.origin.orientation.w = 1
        grid.data.extend(cells)

        markers = MarkerArray()
        body = markers.markers.add()
        stamp(body.header, "base_link", now)
        body.ns, body.id, body.type, body.action = "vehicle", 1, Marker.CUBE, Marker.ADD
        body.frame_locked = True
        fill_pose(body.pose, 0.0, 0.0, 0.28, 0.0)
        body.scale.x, body.scale.y, body.scale.z = 0.95, 0.52, 0.38
        body.color.r, body.color.g, body.color.b, body.color.a = 0.16, 0.48, 0.92, 1
        arrow = markers.markers.add()
        stamp(arrow.header, "base_link", now)
        arrow.ns, arrow.id, arrow.type, arrow.action = "vehicle", 2, Marker.ARROW, Marker.ADD
        arrow.frame_locked = True
        fill_pose(arrow.pose, 0.35, 0.0, 0.28, 0.0)
        arrow.scale.x, arrow.scale.y, arrow.scale.z = 0.55, 0.08, 0.12
        arrow.color.r, arrow.color.g, arrow.color.b, arrow.color.a = 1, 0.78, 0.15, 1
        route = markers.markers.add()
        stamp(route.header, "map", now)
        route.ns, route.id, route.type, route.action = "route", 3, Marker.LINE_STRIP, Marker.ADD
        route.scale.x = 0.08
        route.color.r, route.color.g, route.color.b, route.color.a = 0.15, 0.82, 0.42, 1
        for step in range(72):
            px, py, _ = pose_at(started + step * PERIOD / 72)
            point = route.points.add()
            point.x, point.y, point.z = px, py, 0.04
        label = markers.markers.add()
        stamp(label.header, "base_link", now)
        label.ns, label.id = "vehicle", 4
        label.type, label.action = Marker.TEXT_VIEW_FACING, Marker.ADD
        label.frame_locked = True
        fill_pose(label.pose, 0.0, 0.0, 1.15, 0.0)
        label.scale.z = 0.35
        label.color.r = label.color.g = label.color.b = label.color.a = 1
        label.text = "Autolink"

        width, height, pixels = paint(now)
        image = Image()
        stamp(image.header, "camera", now)
        image.width, image.height = width, height
        image.encoding = "rgb8"
        image.step = width * 3
        image.data = pixels
        camera = CameraInfo()
        stamp(camera.header, "camera", now)
        camera.width, camera.height = width, height
        camera.distortion_model = "plumb_bob"
        camera.d.extend([0, 0, 0, 0, 0])
        camera.k.extend([280, 0, width / 2, 0, 280, height / 2, 0, 0, 1])
        camera.r.extend([1, 0, 0, 0, 1, 0, 0, 0, 1])
        camera.p.extend([280, 0, width / 2, 0, 0, 280, height / 2, 0, 0, 0, 1, 0])

        joints = JointState()
        stamp(joints.header, "base_link", now)
        travel = (now - started) * 1.6
        joints.name.extend(["left_wheel", "right_wheel"])
        joints.position.extend([travel, travel * 0.98])
        joints.velocity.extend([1.6, 1.57])

        fix = NavSatFix()
        stamp(fix.header, "map", now)
        fix.latitude = 31.2304 + 0.00015 * math.sin(now / PERIOD * math.tau)
        fix.longitude = 121.4737 + 0.00015 * math.cos(now / PERIOD * math.tau)
        fix.altitude = 8.0

        writers["/scan"].write(scan)
        writers["/points"].write(cloud)
        writers["/image"].write(image)
        writers["/camera_info"].write(camera)
        writers["/map"].write(grid)
        writers["/tf"].write(transforms)
        writers["/path"].write(path)
        writers["/poses"].write(poses)
        writers["/pose"].write(pose)
        writers["/odom"].write(odom)
        writers["/cmd_vel"].write(command)
        writers["/markers"].write(markers)
        writers["/joint_states"].write(joints)
        writers["/fix"].write(fix)
        if tick % int(RATE) == 0:
            nearest = min(ranges)
            log = Log()
            log.timestamp.sec = int(now)
            log.timestamp.nsec = int((now % 1.0) * 1e9)
            log.name = "foxglove_scene"
            if nearest < 2.0:
                log.level = 3
                log.message = "前方障碍 %.1f m" % nearest
            else:
                log.level = 2
                log.message = "跟踪环形路径，最近障碍 %.1f m" % nearest
            writers["/autolink/rosout"].write(log)
            print("t=%5.1f  xy=(%.1f, %.1f)  v=%.2f m/s  w=%.2f rad/s  nearest=%.1fm" % (
                now - started, x, y, speed, yaw_rate, nearest), flush=True)
        tick += 1
        time.sleep(1.0 / RATE)
    autolink.shutdown()


if __name__ == "__main__":
    main()
