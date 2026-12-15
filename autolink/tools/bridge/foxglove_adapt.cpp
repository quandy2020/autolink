/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/bridge/foxglove_adapt.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>

#include <google/protobuf/descriptor.pb.h>

#include "autolink/tools/bridge/base64.hpp"

#include "ArrowPrimitive.pb.h"
#include "CameraCalibration.pb.h"
#include "CompressedImage.pb.h"
#include "CubePrimitive.pb.h"
#include "CylinderPrimitive.pb.h"
#include "CircleAnnotation.pb.h"
#include "FrameTransform.pb.h"
#include "FrameTransforms.pb.h"
#include "ImageAnnotations.pb.h"
#include "Grid.pb.h"
#include "JointStates.pb.h"
#include "LaserScan.pb.h"
#include "Log.pb.h"
#include "Odometry.pb.h"
#include "LinePrimitive.pb.h"
#include "LocationFix.pb.h"
#include "Point2.pb.h"
#include "Point3InFrame.pb.h"
#include "PointCloud.pb.h"
#include "PointsAnnotation.pb.h"
#include "PoseInFrame.pb.h"
#include "PosesInFrame.pb.h"
#include "RawAudio.pb.h"
#include "RawImage.pb.h"
#include "TextAnnotation.pb.h"
#include "SceneEntityDeletion.pb.h"
#include "SceneUpdate.pb.h"
#include "SpherePrimitive.pb.h"
#include "TextPrimitive.pb.h"
#include "TriangleListPrimitive.pb.h"

namespace autolink {
namespace tools {
namespace bridge {
namespace {

using google::protobuf::Descriptor;
using google::protobuf::FieldDescriptor;
using google::protobuf::Message;

const FieldDescriptor* Find(const Message& message, const char* name) {
    return message.GetDescriptor()->FindFieldByName(name);
}

const Message* Child(const Message& message, const char* name) {
    const auto* field = Find(message, name);
    if (!field || field->cpp_type() != FieldDescriptor::CPPTYPE_MESSAGE) {
        return nullptr;
    }
    return &message.GetReflection()->GetMessage(message, field);
}

// Odometry.pose is PoseWithCovariance, and that pose field is PoseStamped,
// whose pose field is the geometry Pose. Walk until position is present.
const Message* PoseBody(const Message* message) {
    for (int depth = 0; message && depth < 4; ++depth) {
        if (Find(*message, "position")) {
            return message;
        }
        const auto* inner = Child(*message, "pose");
        if (!inner) {
            return message;
        }
        message = inner;
    }
    return message;
}

std::string Text(const Message& message, const char* name) {
    const auto* field = Find(message, name);
    if (!field || field->cpp_type() != FieldDescriptor::CPPTYPE_STRING) {
        return {};
    }
    return message.GetReflection()->GetString(message, field);
}

double Number(const Message& message, const char* name) {
    const auto* field = Find(message, name);
    if (!field || field->is_repeated()) {
        return 0;
    }
    const auto* reflection = message.GetReflection();
    switch (field->cpp_type()) {
        case FieldDescriptor::CPPTYPE_DOUBLE:
            return reflection->GetDouble(message, field);
        case FieldDescriptor::CPPTYPE_FLOAT:
            return reflection->GetFloat(message, field);
        case FieldDescriptor::CPPTYPE_INT32:
            return reflection->GetInt32(message, field);
        case FieldDescriptor::CPPTYPE_INT64:
            return static_cast<double>(reflection->GetInt64(message, field));
        case FieldDescriptor::CPPTYPE_UINT32:
            return reflection->GetUInt32(message, field);
        case FieldDescriptor::CPPTYPE_UINT64:
            return static_cast<double>(reflection->GetUInt64(message, field));
        case FieldDescriptor::CPPTYPE_ENUM:
            return reflection->GetEnumValue(message, field);
        case FieldDescriptor::CPPTYPE_BOOL:
            return reflection->GetBool(message, field) ? 1 : 0;
        default:
            return 0;
    }
}

int RepeatedCount(const Message& message, const char* name) {
    const auto* field = Find(message, name);
    if (!field || !field->is_repeated()) {
        return 0;
    }
    return message.GetReflection()->FieldSize(message, field);
}

double RepeatedNumber(const Message& message, const char* name, int index) {
    const auto* field = Find(message, name);
    const auto* reflection = message.GetReflection();
    switch (field->cpp_type()) {
        case FieldDescriptor::CPPTYPE_DOUBLE:
            return reflection->GetRepeatedDouble(message, field, index);
        case FieldDescriptor::CPPTYPE_FLOAT:
            return reflection->GetRepeatedFloat(message, field, index);
        case FieldDescriptor::CPPTYPE_INT32:
            return reflection->GetRepeatedInt32(message, field, index);
        case FieldDescriptor::CPPTYPE_ENUM:
            return reflection->GetRepeatedEnumValue(message, field, index);
        default:
            return 0;
    }
}

void CopyDoubles(const Message& message, const char* name,
                 google::protobuf::RepeatedField<double>* out) {
    const int count = RepeatedCount(message, name);
    out->Reserve(count);
    for (int i = 0; i < count; ++i) {
        out->Add(RepeatedNumber(message, name, i));
    }
}

void CopyStamp(const Message* header, google::protobuf::Timestamp* stamp) {
    if (!header) {
        return;
    }
    const auto* time = Child(*header, "stamp");
    if (!time) {
        return;
    }
    stamp->set_seconds(static_cast<int64_t>(Number(*time, "sec")));
    stamp->set_nanos(static_cast<int32_t>(Number(*time, "nanosec")));
}

std::string FrameId(const Message* header) {
    return header ? Text(*header, "frame_id") : std::string();
}

template <typename Vec>
void CopyVec3(const Message& source, Vec* out) {
    out->set_x(Number(source, "x"));
    out->set_y(Number(source, "y"));
    out->set_z(Number(source, "z"));
}

void CopyQuat(const Message* source, foxglove::Quaternion* out) {
    double x = 0, y = 0, z = 0, w = 0;
    if (source) {
        x = Number(*source, "x");
        y = Number(*source, "y");
        z = Number(*source, "z");
        w = Number(*source, "w");
    }
    if (x == 0 && y == 0 && z == 0 && w == 0) {
        w = 1;
    }
    out->set_x(x);
    out->set_y(y);
    out->set_z(z);
    out->set_w(w);
}

void CopyPose(const Message* source, foxglove::Pose* out) {
    if (source) {
        if (const auto* position = Child(*source, "position")) {
            CopyVec3(*position, out->mutable_position());
        }
        CopyQuat(Child(*source, "orientation"), out->mutable_orientation());
    } else {
        out->mutable_orientation()->set_w(1);
    }
}

void CopyColor(const Message* source, foxglove::Color* out) {
    double alpha = 1;
    if (source) {
        out->set_r(Number(*source, "r"));
        out->set_g(Number(*source, "g"));
        out->set_b(Number(*source, "b"));
        alpha = Number(*source, "a");
        if (alpha == 0) {
            alpha = 1;
        }
    }
    out->set_a(alpha);
}

void CopyPoints(const Message& source, const char* name,
                google::protobuf::RepeatedPtrField<foxglove::Point3>* out) {
    const auto* field = Find(source, name);
    if (!field) {
        return;
    }
    const auto* reflection = source.GetReflection();
    const int count = reflection->FieldSize(source, field);
    for (int i = 0; i < count; ++i) {
        CopyVec3(reflection->GetRepeatedMessage(source, field, i),
                 out->Add());
    }
}

// automsgs PointField matches ROS: INT8=1 … FLOAT64=8.
// foxglove PackedElementField swaps the signedness of each integer width.
foxglove::PackedElementField::NumericType PackType(int datatype) {
    using Field = foxglove::PackedElementField;
    switch (datatype) {
        case 1:
            return Field::INT8;
        case 2:
            return Field::UINT8;
        case 3:
            return Field::INT16;
        case 4:
            return Field::UINT16;
        case 5:
            return Field::INT32;
        case 6:
            return Field::UINT32;
        case 7:
            return Field::FLOAT32;
        case 8:
            return Field::FLOAT64;
        default:
            return Field::UNKNOWN;
    }
}

// One foxglove.PointCloud frame must stay inside the 16 MiB binary limit.
// Stride-thin packed points above this budget; smaller clouds are copied whole.
constexpr std::size_t kPointCloudByteBudget = 4u * 1024u * 1024u;

bool ThinCloud(const std::string& data, std::size_t point_step, std::string* out) {
    if (point_step == 0 || data.size() <= kPointCloudByteBudget) {
        return false;
    }
    if (point_step > kPointCloudByteBudget) {
        if (data.size() < point_step) {
            return false;
        }
        out->assign(data.data(), point_step);
        return true;
    }
    const std::size_t points = data.size() / point_step;
    const std::size_t max_points = kPointCloudByteBudget / point_step;
    if (points <= max_points) {
        return false;
    }
    const std::size_t step = (points + max_points - 1) / max_points;
    const std::size_t kept = (points + step - 1) / step;
    out->resize(kept * point_step);
    for (std::size_t index = 0, count = 0; index < points; index += step, ++count) {
        std::memcpy(out->data() + count * point_step,
                    data.data() + index * point_step, point_step);
    }
    return true;
}

bool EncodePointCloud(const Message& source, std::string* out) {
    foxglove::PointCloud cloud;
    const auto* header = Child(source, "header");
    CopyStamp(header, cloud.mutable_timestamp());
    cloud.set_frame_id(FrameId(header));
    cloud.mutable_pose()->mutable_orientation()->set_w(1);
    const auto point_step = static_cast<uint32_t>(Number(source, "point_step"));
    cloud.set_point_stride(point_step);
    std::string scratch;
    const std::string* bytes = nullptr;
    if (const auto* field = Find(source, "data")) {
        if (field->cpp_type() == FieldDescriptor::CPPTYPE_STRING) {
            bytes = &source.GetReflection()->GetStringReference(source, field,
                                                                &scratch);
        }
    }
    if (bytes) {
        std::string thinned;
        if (ThinCloud(*bytes, point_step, &thinned)) {
            cloud.set_data(std::move(thinned));
        } else {
            cloud.set_data(*bytes);
        }
    }
    const auto* fields = Find(source, "fields");
    if (fields) {
        const auto* reflection = source.GetReflection();
        const int count = reflection->FieldSize(source, fields);
        for (int i = 0; i < count; ++i) {
            const auto& field =
                reflection->GetRepeatedMessage(source, fields, i);
            auto* packed = cloud.add_fields();
            packed->set_name(Text(field, "name"));
            packed->set_offset(static_cast<uint32_t>(Number(field, "offset")));
            packed->set_type(PackType(static_cast<int>(Number(field, "datatype"))));
        }
    }
    return cloud.SerializeToString(out);
}

bool EncodeLaser(const Message& source, std::string* out) {
    foxglove::LaserScan scan;
    const auto* header = Child(source, "header");
    CopyStamp(header, scan.mutable_timestamp());
    scan.set_frame_id(FrameId(header));
    scan.mutable_pose()->mutable_orientation()->set_w(1);
    scan.set_start_angle(Number(source, "angle_min"));
    scan.set_end_angle(Number(source, "angle_max"));
    CopyDoubles(source, "ranges", scan.mutable_ranges());
    CopyDoubles(source, "intensities", scan.mutable_intensities());
    return scan.SerializeToString(out);
}

bool EncodeRawImage(const Message& source, std::string* out) {
    foxglove::RawImage image;
    const auto* header = Child(source, "header");
    CopyStamp(header, image.mutable_timestamp());
    image.set_frame_id(FrameId(header));
    image.set_width(static_cast<uint32_t>(Number(source, "width")));
    image.set_height(static_cast<uint32_t>(Number(source, "height")));
    image.set_encoding(Text(source, "encoding"));
    image.set_step(static_cast<uint32_t>(Number(source, "step")));
    image.set_data(Text(source, "data"));
    return image.SerializeToString(out);
}

bool EncodeCompressedImage(const Message& source, std::string* out) {
    foxglove::CompressedImage image;
    const auto* header = Child(source, "header");
    CopyStamp(header, image.mutable_timestamp());
    image.set_frame_id(FrameId(header));
    auto format = Text(source, "format");
    const auto slash = format.find(';');
    if (slash != std::string::npos) {
        format.resize(slash);
    }
    image.set_format(format.empty() ? "jpeg" : format);
    image.set_data(Text(source, "data"));
    return image.SerializeToString(out);
}

bool EncodeCamera(const Message& source, std::string* out) {
    foxglove::CameraCalibration camera;
    const auto* header = Child(source, "header");
    CopyStamp(header, camera.mutable_timestamp());
    camera.set_frame_id(FrameId(header));
    camera.set_width(static_cast<uint32_t>(Number(source, "width")));
    camera.set_height(static_cast<uint32_t>(Number(source, "height")));
    camera.set_distortion_model(Text(source, "distortion_model"));
    CopyDoubles(source, "d", camera.mutable_d());
    CopyDoubles(source, "k", camera.mutable_k());
    CopyDoubles(source, "r", camera.mutable_r());
    CopyDoubles(source, "p", camera.mutable_p());
    return camera.SerializeToString(out);
}

bool EncodeFix(const Message& source, std::string* out) {
    foxglove::LocationFix fix;
    const auto* header = Child(source, "header");
    CopyStamp(header, fix.mutable_timestamp());
    fix.set_frame_id(FrameId(header));
    fix.set_latitude(Number(source, "latitude"));
    fix.set_longitude(Number(source, "longitude"));
    fix.set_altitude(Number(source, "altitude"));
    CopyDoubles(source, "position_covariance", fix.mutable_position_covariance());
    fix.set_position_covariance_type(
        static_cast<foxglove::LocationFix::PositionCovarianceType>(
            static_cast<int>(Number(source, "position_covariance_type"))));
    return fix.SerializeToString(out);
}

bool EncodeGrid(const Message& source, std::string* out) {
    foxglove::Grid grid;
    const auto* header = Child(source, "header");
    CopyStamp(header, grid.mutable_timestamp());
    grid.set_frame_id(FrameId(header));
    const auto* info = Child(source, "info");
    const auto width = info ? static_cast<uint32_t>(Number(*info, "width")) : 0;
    const auto resolution = info ? Number(*info, "resolution") : 0;
    grid.set_column_count(width);
    grid.mutable_cell_size()->set_x(resolution);
    grid.mutable_cell_size()->set_y(resolution);
    CopyPose(info ? Child(*info, "origin") : nullptr, grid.mutable_pose());
    grid.set_cell_stride(1);
    grid.set_row_stride(width);
    auto* field = grid.add_fields();
    field->set_name("occupancy");
    field->set_offset(0);
    field->set_type(foxglove::PackedElementField::INT8);
    const int cells = RepeatedCount(source, "data");
    std::string bytes(static_cast<size_t>(cells), '\0');
    for (int i = 0; i < cells; ++i) {
        const auto value = static_cast<int>(RepeatedNumber(source, "data", i));
        bytes[static_cast<size_t>(i)] = static_cast<char>(static_cast<int8_t>(value));
    }
    grid.set_data(std::move(bytes));
    return grid.SerializeToString(out);
}

bool EncodeTransforms(const Message& source, std::string* out) {
    foxglove::FrameTransforms transforms;
    const auto* field = Find(source, "transforms");
    if (!field) {
        return false;
    }
    const auto* reflection = source.GetReflection();
    const int count = reflection->FieldSize(source, field);
    for (int i = 0; i < count; ++i) {
        const auto& stamped =
            reflection->GetRepeatedMessage(source, field, i);
        const auto* header = Child(stamped, "header");
        auto* transform = transforms.add_transforms();
        CopyStamp(header, transform->mutable_timestamp());
        transform->set_parent_frame_id(FrameId(header));
        transform->set_child_frame_id(Text(stamped, "child_frame_id"));
        if (const auto* pose = Child(stamped, "transform")) {
            if (const auto* translation = Child(*pose, "translation")) {
                CopyVec3(*translation, transform->mutable_translation());
            }
            CopyQuat(Child(*pose, "rotation"), transform->mutable_rotation());
        } else {
            transform->mutable_rotation()->set_w(1);
        }
    }
    return transforms.SerializeToString(out);
}

const Message* TwistBody(const Message* message) {
    if (message && !Child(*message, "linear")) {
        if (const auto* inner = Child(*message, "twist")) {
            return inner;
        }
    }
    return message;
}

bool EncodeOdometry(const Message& source, std::string* out) {
    foxglove::Odometry odom;
    const auto* header = Child(source, "header");
    CopyStamp(header, odom.mutable_timestamp());
    odom.set_frame_id(FrameId(header));
    odom.set_body_frame_id(Text(source, "child_frame_id"));
    CopyPose(PoseBody(Child(source, "pose")), odom.mutable_pose());
    if (const auto* twist = TwistBody(Child(source, "twist"))) {
        if (const auto* linear = Child(*twist, "linear")) {
            CopyVec3(*linear, odom.mutable_linear_velocity());
        }
        if (const auto* angular = Child(*twist, "angular")) {
            CopyVec3(*angular, odom.mutable_angular_velocity());
        }
    }
    return odom.SerializeToString(out);
}

bool EncodePose(const Message& source, std::string* out) {
    foxglove::PoseInFrame pose;
    const auto* header = Child(source, "header");
    CopyStamp(header, pose.mutable_timestamp());
    pose.set_frame_id(FrameId(header));
    CopyPose(PoseBody(Child(source, "pose")), pose.mutable_pose());
    return pose.SerializeToString(out);
}

bool EncodePoses(const Message& source, std::string* out) {
    foxglove::PosesInFrame poses;
    const auto* header = Child(source, "header");
    CopyStamp(header, poses.mutable_timestamp());
    poses.set_frame_id(FrameId(header));
    const auto* field = Find(source, "poses");
    if (field) {
        const auto* reflection = source.GetReflection();
        const int count = reflection->FieldSize(source, field);
        for (int i = 0; i < count; ++i) {
            const auto& item = reflection->GetRepeatedMessage(source, field, i);
            const auto* pose = Child(item, "pose");
            CopyPose(pose ? pose : &item, poses.add_poses());
        }
    }
    return poses.SerializeToString(out);
}

bool EncodeLog(const Message& source, std::string* out) {
    foxglove::Log log;
    if (const auto* time = Child(source, "timestamp")) {
        auto* stamp = log.mutable_timestamp();
        stamp->set_seconds(static_cast<int64_t>(Number(*time, "sec")));
        stamp->set_nanos(static_cast<int32_t>(Number(*time, "nsec")));
    }
    // autolink.proto.Log uses the same numbers: 2 INFO, 3 WARNING, 4 ERROR, 5 FATAL.
    const int level = static_cast<int>(Number(source, "level"));
    if (level >= foxglove::Log::UNKNOWN && level <= foxglove::Log::FATAL) {
        log.set_level(static_cast<foxglove::Log::Level>(level));
    }
    log.set_message(Text(source, "message"));
    log.set_name(Text(source, "name"));
    return log.SerializeToString(out);
}

bool EncodeFrameTransform(const Message& source, std::string* out) {
    foxglove::FrameTransform transform;
    const auto* header = Child(source, "header");
    CopyStamp(header, transform.mutable_timestamp());
    transform.set_parent_frame_id(FrameId(header));
    transform.set_child_frame_id(Text(source, "child_frame_id"));
    if (const auto* pose = Child(source, "transform")) {
        if (const auto* translation = Child(*pose, "translation")) {
            CopyVec3(*translation, transform.mutable_translation());
        }
        CopyQuat(Child(*pose, "rotation"), transform.mutable_rotation());
    } else {
        transform.mutable_rotation()->set_w(1);
    }
    return transform.SerializeToString(out);
}

bool EncodePoint3(const Message& source, std::string* out) {
    foxglove::Point3InFrame point;
    const auto* header = Child(source, "header");
    CopyStamp(header, point.mutable_timestamp());
    point.set_frame_id(FrameId(header));
    if (const auto* position = Child(source, "point")) {
        CopyVec3(*position, point.mutable_point());
    }
    return point.SerializeToString(out);
}

bool EncodeGridCells(const Message& source, std::string* out) {
    foxglove::PointCloud cloud;
    const auto* header = Child(source, "header");
    CopyStamp(header, cloud.mutable_timestamp());
    cloud.set_frame_id(FrameId(header));
    cloud.mutable_pose()->mutable_orientation()->set_w(1);
    cloud.set_point_stride(12);
    const auto* cells = Find(source, "cells");
    std::string bytes;
    if (cells) {
        const auto* reflection = source.GetReflection();
        const int count = reflection->FieldSize(source, cells);
        bytes.resize(static_cast<size_t>(count) * 12);
        for (int i = 0; i < count; ++i) {
            const auto& cell = reflection->GetRepeatedMessage(source, cells, i);
            const float xyz[3] = {static_cast<float>(Number(cell, "x")),
                                  static_cast<float>(Number(cell, "y")),
                                  static_cast<float>(Number(cell, "z"))};
            std::memcpy(&bytes[static_cast<size_t>(i) * 12], xyz, 12);
        }
        cloud.set_point_stride(12);
    }
    cloud.set_data(std::move(bytes));
    for (int i = 0; i < 3; ++i) {
        auto* field = cloud.add_fields();
        field->set_name(i == 0 ? "x" : i == 1 ? "y" : "z");
        field->set_offset(static_cast<uint32_t>(i * 4));
        field->set_type(foxglove::PackedElementField::FLOAT32);
    }
    return cloud.SerializeToString(out);
}

void AddPolygon(const Message& stamped, foxglove::SceneUpdate* update,
                const std::string& id) {
    auto* entity = update->add_entities();
    const auto* header = Child(stamped, "header");
    CopyStamp(header, entity->mutable_timestamp());
    entity->set_frame_id(FrameId(header));
    entity->set_id(id);
    auto* line = entity->add_lines();
    line->set_type(foxglove::LinePrimitive::LINE_STRIP);
    line->mutable_pose()->mutable_orientation()->set_w(1);
    line->set_thickness(0.05);
    auto* color = line->mutable_color();
    color->set_r(0.15);
    color->set_g(0.82);
    color->set_b(0.42);
    color->set_a(1);
    if (const auto* polygon = Child(stamped, "polygon")) {
        CopyPoints(*polygon, "points", line->mutable_points());
    }
    if (line->points_size() > 1) {
        const double x = line->points(0).x();
        const double y = line->points(0).y();
        const double z = line->points(0).z();
        auto* closing = line->add_points();
        closing->set_x(x);
        closing->set_y(y);
        closing->set_z(z);
    }
}

void AddDetectionBox(foxglove::SceneEntity* entity, const Message& box,
                     const std::string& label) {
    auto* cube = entity->add_cubes();
    CopyPose(Child(box, "center"), cube->mutable_pose());
    if (const auto* size = Child(box, "size")) {
        CopyVec3(*size, cube->mutable_size());
    }
    auto* color = cube->mutable_color();
    color->set_r(0.1);
    color->set_g(0.75);
    color->set_b(0.95);
    color->set_a(0.35);
    if (label.empty()) {
        return;
    }
    auto* text = entity->add_texts();
    CopyPose(Child(box, "center"), text->mutable_pose());
    text->set_billboard(true);
    text->set_font_size(0.25);
    text->set_text(label);
    text->mutable_color()->set_r(1);
    text->mutable_color()->set_g(1);
    text->mutable_color()->set_b(1);
    text->mutable_color()->set_a(1);
}

std::string DetectionLabel(const Message& detection) {
    const auto* results = Find(detection, "results");
    if (results && detection.GetReflection()->FieldSize(detection, results) > 0) {
        const auto& item =
            detection.GetReflection()->GetRepeatedMessage(detection, results, 0);
        if (const auto* hypothesis = Child(item, "hypothesis")) {
            const auto name = Text(*hypothesis, "class_id");
            if (!name.empty()) {
                return name;
            }
        }
    }
    return Text(detection, "id");
}

bool EncodeDetections(const Message& source, std::string* out) {
    foxglove::SceneUpdate update;
    auto* entity = update.add_entities();
    const auto* header = Child(source, "header");
    CopyStamp(header, entity->mutable_timestamp());
    entity->set_frame_id(FrameId(header));
    entity->set_id("detections");
    const auto* boxes = Find(source, "boxes");
    const auto* detections = Find(source, "detections");
    if (const auto* bbox = Child(source, "bbox")) {
        AddDetectionBox(entity, *bbox, DetectionLabel(source));
    } else if (boxes || detections) {
        const auto* field = boxes ? boxes : detections;
        const auto* reflection = source.GetReflection();
        const int count = reflection->FieldSize(source, field);
        for (int i = 0; i < count; ++i) {
            const auto& item = reflection->GetRepeatedMessage(source, field, i);
            const auto* bbox = Child(item, "bbox");
            AddDetectionBox(entity, bbox ? *bbox : item,
                            bbox ? DetectionLabel(item) : std::string());
        }
    }
    return update.SerializeToString(out);
}

bool EncodePolygons(const Message& source, std::string* out) {
    foxglove::SceneUpdate update;
    if (source.GetDescriptor()->name() == "PolygonArray") {
        const auto* field = Find(source, "polygons");
        if (field) {
            const auto* reflection = source.GetReflection();
            const int count = reflection->FieldSize(source, field);
            for (int i = 0; i < count; ++i) {
                AddPolygon(reflection->GetRepeatedMessage(source, field, i),
                           &update, "polygon/" + std::to_string(i));
            }
        }
    } else {
        AddPolygon(source, &update, "polygon");
    }
    return update.SerializeToString(out);
}

void CopyPoint2(const Message& source, foxglove::Point2* out) {
    out->set_x(Number(source, "x"));
    out->set_y(Number(source, "y"));
}

void AddImageBox(const Message& box, foxglove::ImageAnnotations* annotations,
                 const std::string& label) {
    const auto* center = Child(box, "center");
    const auto* position = center ? Child(*center, "position") : nullptr;
    const double cx = position ? Number(*position, "x") : 0;
    const double cy = position ? Number(*position, "y") : 0;
    const double theta = center ? Number(*center, "theta") : 0;
    const double half_x = Number(box, "size_x") * 0.5;
    const double half_y = Number(box, "size_y") * 0.5;
    const double cosine = std::cos(theta);
    const double sine = std::sin(theta);
    auto* loop = annotations->add_points();
    loop->set_type(foxglove::PointsAnnotation::LINE_LOOP);
    loop->set_thickness(2);
    auto* outline = loop->mutable_outline_color();
    outline->set_r(0.1);
    outline->set_g(0.9);
    outline->set_b(0.4);
    outline->set_a(1);
    const double corners[4][2] = {{-half_x, -half_y}, {half_x, -half_y},
                                  {half_x, half_y}, {-half_x, half_y}};
    for (const auto& corner : corners) {
        auto* point = loop->add_points();
        point->set_x(cx + cosine * corner[0] - sine * corner[1]);
        point->set_y(cy + sine * corner[0] + cosine * corner[1]);
    }
    if (label.empty()) {
        return;
    }
    auto* text = annotations->add_texts();
    text->mutable_position()->set_x(cx);
    text->mutable_position()->set_y(cy);
    text->set_text(label);
    text->set_font_size(14);
    text->mutable_text_color()->set_r(1);
    text->mutable_text_color()->set_g(1);
    text->mutable_text_color()->set_b(1);
    text->mutable_text_color()->set_a(1);
}

bool EncodeImageMarker(const Message& source, foxglove::ImageAnnotations* out) {
    if (static_cast<int>(Number(source, "action")) == 1) {
        return true;
    }
    const int type = static_cast<int>(Number(source, "type"));
    if (type == 0) {
        auto* circle = out->add_circles();
        if (const auto* position = Child(source, "position")) {
            CopyPoint2(*position, circle->mutable_position());
        }
        const double scale = Number(source, "scale");
        circle->set_diameter(scale > 0 ? scale : 4);
        circle->set_thickness(1);
        CopyColor(Child(source, "fill_color"), circle->mutable_fill_color());
        CopyColor(Child(source, "outline_color"), circle->mutable_outline_color());
        return true;
    }
    auto* points = out->add_points();
    points->set_type(type == 2   ? foxglove::PointsAnnotation::LINE_LIST
                     : type == 3 ? foxglove::PointsAnnotation::LINE_LOOP
                     : type == 4 ? foxglove::PointsAnnotation::POINTS
                                 : foxglove::PointsAnnotation::LINE_STRIP);
    const double scale = Number(source, "scale");
    points->set_thickness(scale > 0 ? scale : 1);
    CopyColor(Child(source, "outline_color"), points->mutable_outline_color());
    CopyColor(Child(source, "fill_color"), points->mutable_fill_color());
    const auto* field = Find(source, "points");
    if (!field) {
        return true;
    }
    const auto* reflection = source.GetReflection();
    const int count = reflection->FieldSize(source, field);
    for (int i = 0; i < count; ++i) {
        CopyPoint2(reflection->GetRepeatedMessage(source, field, i),
                   points->add_points());
    }
    return true;
}

bool EncodeAnnotations(const Message& source, std::string* out) {
    foxglove::ImageAnnotations annotations;
    const auto* header = Child(source, "header");
    CopyStamp(header, annotations.mutable_timestamp());
    const auto name = source.GetDescriptor()->name();
    if (name == "ImageMarker") {
        EncodeImageMarker(source, &annotations);
    } else if (Child(source, "bbox")) {
        AddImageBox(*Child(source, "bbox"), &annotations, DetectionLabel(source));
    } else if (const auto* field = Find(source, "detections")
                                       ? Find(source, "detections")
                                       : Find(source, "boxes")) {
        const auto* reflection = source.GetReflection();
        const int count = reflection->FieldSize(source, field);
        for (int i = 0; i < count; ++i) {
            const auto& item = reflection->GetRepeatedMessage(source, field, i);
            const auto* bbox = Child(item, "bbox");
            AddImageBox(bbox ? *bbox : item, &annotations,
                        bbox ? DetectionLabel(item) : std::string());
        }
    }
    return annotations.SerializeToString(out);
}

bool EncodeAudio(const Message& source, std::string* out) {
    foxglove::RawAudio audio;
    const auto* header = Child(source, "header");
    CopyStamp(header, audio.mutable_timestamp());
    audio.set_data(Text(source, "data"));
    const auto* info = Child(source, "info");
    std::string format = info ? Text(*info, "sample_format") : std::string();
    if (format == "S16LE" || format == "s16le" || format.empty()) {
        format = "pcm-s16";
    } else if (format.find("alaw") != std::string::npos ||
               format.find("ALAW") != std::string::npos) {
        format = "g711-alaw";
    } else if (format.find("ulaw") != std::string::npos ||
               format.find("ULAW") != std::string::npos) {
        format = "g711-ulaw";
    }
    audio.set_format(format);
    const auto rate = info ? static_cast<uint32_t>(Number(*info, "sample_rate")) : 0;
    const auto channels = info ? static_cast<uint32_t>(Number(*info, "channels")) : 0;
    audio.set_sample_rate(rate == 0 ? 1 : rate);
    audio.set_number_of_channels(channels == 0 ? 1 : channels);
    return audio.SerializeToString(out);
}

bool EncodeJoints(const Message& source, std::string* out) {
    foxglove::JointStates states;
    CopyStamp(Child(source, "header"), states.mutable_timestamp());
    const int count = RepeatedCount(source, "name");
    for (int i = 0; i < count; ++i) {
        auto* joint = states.add_joints();
        const auto* names = Find(source, "name");
        joint->set_name(source.GetReflection()->GetRepeatedString(source, names, i));
        if (i < RepeatedCount(source, "position")) {
            joint->set_position(RepeatedNumber(source, "position", i));
        }
        if (i < RepeatedCount(source, "velocity")) {
            joint->set_velocity(RepeatedNumber(source, "velocity", i));
        }
        if (i < RepeatedCount(source, "effort")) {
            joint->set_effort(RepeatedNumber(source, "effort", i));
        }
    }
    return states.SerializeToString(out);
}

void AddLine(const Message& marker, foxglove::SceneEntity* entity, int type) {
    auto* line = entity->add_lines();
    line->set_type(type == 5 ? foxglove::LinePrimitive::LINE_LIST
                             : foxglove::LinePrimitive::LINE_STRIP);
    line->mutable_pose()->mutable_orientation()->set_w(1);
    const auto* scale = Child(marker, "scale");
    const double thickness = scale ? Number(*scale, "x") : 0;
    line->set_thickness(thickness > 0 ? thickness : 0.05);
    CopyPoints(marker, "points", line->mutable_points());
    CopyColor(Child(marker, "color"), line->mutable_color());
}

void AddCubes(const Message& marker, foxglove::SceneEntity* entity, bool list) {
    const auto* scale = Child(marker, "scale");
    const auto* color = Child(marker, "color");
    const auto* pose = Child(marker, "pose");
    const int points = RepeatedCount(marker, "points");
    const int count = list && points > 0 ? points : 1;
    const auto* point_field = Find(marker, "points");
    for (int i = 0; i < count; ++i) {
        auto* cube = entity->add_cubes();
        if (list && point_field) {
            CopyVec3(marker.GetReflection()->GetRepeatedMessage(
                         marker, point_field, i),
                     cube->mutable_pose()->mutable_position());
            CopyQuat(pose ? Child(*pose, "orientation") : nullptr,
                     cube->mutable_pose()->mutable_orientation());
        } else {
            CopyPose(pose, cube->mutable_pose());
        }
        if (scale) {
            CopyVec3(*scale, cube->mutable_size());
        }
        CopyColor(color, cube->mutable_color());
    }
}

void FillMarker(const Message& marker, foxglove::SceneUpdate* update) {
    const int action = static_cast<int>(Number(marker, "action"));
    const auto id = Text(marker, "ns") + "/" +
                    std::to_string(static_cast<int>(Number(marker, "id")));
    const auto* header = Child(marker, "header");
    if (action == 3) {
        auto* deletion = update->add_deletions();
        CopyStamp(header, deletion->mutable_timestamp());
        deletion->set_type(foxglove::SceneEntityDeletion::ALL);
        return;
    }
    if (action == 2) {
        auto* deletion = update->add_deletions();
        CopyStamp(header, deletion->mutable_timestamp());
        deletion->set_type(foxglove::SceneEntityDeletion::MATCHING_ID);
        deletion->set_id(id);
        return;
    }
    auto* entity = update->add_entities();
    CopyStamp(header, entity->mutable_timestamp());
    entity->set_frame_id(FrameId(header));
    entity->set_id(id);
    entity->set_frame_locked(Number(marker, "frame_locked") != 0);
    if (const auto* life = Child(marker, "lifetime")) {
        entity->mutable_lifetime()->set_seconds(
            static_cast<int64_t>(Number(*life, "sec")));
        entity->mutable_lifetime()->set_nanos(
            static_cast<int32_t>(Number(*life, "nanosec")));
    }
    const int type = static_cast<int>(Number(marker, "type"));
    const auto* pose = Child(marker, "pose");
    const auto* scale = Child(marker, "scale");
    const auto* color = Child(marker, "color");
    if (type == 0) {
        auto* arrow = entity->add_arrows();
        CopyPose(pose, arrow->mutable_pose());
        const double length = scale ? Number(*scale, "x") : 1;
        const double diameter = scale ? Number(*scale, "y") : 0.1;
        arrow->set_shaft_length(length > 0 ? length : 1);
        arrow->set_shaft_diameter(diameter > 0 ? diameter : 0.1);
        arrow->set_head_length(scale && Number(*scale, "z") > 0
                                   ? Number(*scale, "z")
                                   : arrow->shaft_length() * 0.2);
        arrow->set_head_diameter(arrow->shaft_diameter() * 2);
        CopyColor(color, arrow->mutable_color());
    } else if (type == 1 || type == 6) {
        AddCubes(marker, entity, type == 6);
    } else if (type == 2 || type == 7) {
        const int points = RepeatedCount(marker, "points");
        const int count = type == 7 && points > 0 ? points : 1;
        const auto* point_field = Find(marker, "points");
        for (int i = 0; i < count; ++i) {
            auto* sphere = entity->add_spheres();
            if (type == 7 && point_field) {
                CopyVec3(marker.GetReflection()->GetRepeatedMessage(
                             marker, point_field, i),
                         sphere->mutable_pose()->mutable_position());
                CopyQuat(pose ? Child(*pose, "orientation") : nullptr,
                         sphere->mutable_pose()->mutable_orientation());
            } else {
                CopyPose(pose, sphere->mutable_pose());
            }
            if (scale) {
                CopyVec3(*scale, sphere->mutable_size());
            }
            CopyColor(color, sphere->mutable_color());
        }
    } else if (type == 3) {
        auto* cylinder = entity->add_cylinders();
        CopyPose(pose, cylinder->mutable_pose());
        if (scale) {
            cylinder->mutable_size()->set_x(Number(*scale, "x"));
            cylinder->mutable_size()->set_y(
                Number(*scale, "y") > 0 ? Number(*scale, "y")
                                        : Number(*scale, "x"));
            cylinder->mutable_size()->set_z(Number(*scale, "z"));
        }
        cylinder->set_bottom_scale(1);
        cylinder->set_top_scale(1);
        CopyColor(color, cylinder->mutable_color());
    } else if (type == 4 || type == 5 || type == 8) {
        AddLine(marker, entity, type == 5 ? 5 : 4);
    } else if (type == 9) {
        auto* text = entity->add_texts();
        CopyPose(pose, text->mutable_pose());
        text->set_billboard(true);
        const double size = scale ? Number(*scale, "z") : 0.2;
        text->set_font_size(size > 0 ? size : 0.2);
        text->set_text(Text(marker, "text"));
        CopyColor(color, text->mutable_color());
    } else if (type == 11) {
        auto* triangles = entity->add_triangles();
        CopyPose(pose, triangles->mutable_pose());
        CopyPoints(marker, "points", triangles->mutable_points());
        CopyColor(color, triangles->mutable_color());
    } else {
        AddCubes(marker, entity, false);
    }
}

bool EncodeScene(const Message& source, bool array, std::string* out) {
    foxglove::SceneUpdate update;
    if (!array) {
        FillMarker(source, &update);
    } else {
        const auto* field = Find(source, "markers");
        if (!field) {
            return false;
        }
        const auto* reflection = source.GetReflection();
        const int count = reflection->FieldSize(source, field);
        for (int i = 0; i < count; ++i) {
            FillMarker(reflection->GetRepeatedMessage(source, field, i),
                       &update);
        }
    }
    return update.SerializeToString(out);
}

const Descriptor* KindDescriptor(FoxgloveKind kind) {
    switch (kind) {
        case FoxgloveKind::kFrameTransforms:
            return foxglove::FrameTransforms::descriptor();
        case FoxgloveKind::kPointCloud:
            return foxglove::PointCloud::descriptor();
        case FoxgloveKind::kLaserScan:
            return foxglove::LaserScan::descriptor();
        case FoxgloveKind::kRawImage:
            return foxglove::RawImage::descriptor();
        case FoxgloveKind::kCompressedImage:
            return foxglove::CompressedImage::descriptor();
        case FoxgloveKind::kCameraCalibration:
            return foxglove::CameraCalibration::descriptor();
        case FoxgloveKind::kLocationFix:
            return foxglove::LocationFix::descriptor();
        case FoxgloveKind::kGrid:
            return foxglove::Grid::descriptor();
        case FoxgloveKind::kPosesInFrame:
            return foxglove::PosesInFrame::descriptor();
        case FoxgloveKind::kPoseInFrame:
            return foxglove::PoseInFrame::descriptor();
        case FoxgloveKind::kOdometry:
            return foxglove::Odometry::descriptor();
        case FoxgloveKind::kJointStates:
            return foxglove::JointStates::descriptor();
        case FoxgloveKind::kSceneUpdate:
            return foxglove::SceneUpdate::descriptor();
        case FoxgloveKind::kLog:
            return foxglove::Log::descriptor();
        case FoxgloveKind::kNone:
            return nullptr;
    }
    return nullptr;
}

}  // namespace

FoxgloveKind MatchFoxglove(const std::string& type) {
    if (type == "automsgs.msgs.tf2_msgs.TFMessage") {
        return FoxgloveKind::kFrameTransforms;
    }
    if (type == "automsgs.msgs.sensor_msgs.PointCloud2") {
        return FoxgloveKind::kPointCloud;
    }
    if (type == "automsgs.msgs.sensor_msgs.LaserScan") {
        return FoxgloveKind::kLaserScan;
    }
    if (type == "automsgs.msgs.sensor_msgs.Image") {
        return FoxgloveKind::kRawImage;
    }
    if (type == "automsgs.msgs.sensor_msgs.CompressedImage") {
        return FoxgloveKind::kCompressedImage;
    }
    if (type == "automsgs.msgs.sensor_msgs.CameraInfo") {
        return FoxgloveKind::kCameraCalibration;
    }
    if (type == "automsgs.msgs.sensor_msgs.NavSatFix") {
        return FoxgloveKind::kLocationFix;
    }
    if (type == "automsgs.msgs.map_msgs.OccupancyGrid") {
        return FoxgloveKind::kGrid;
    }
    if (type == "automsgs.msgs.nav_msgs.Path" ||
        type == "automsgs.msgs.geometry_msgs.PoseArray") {
        return FoxgloveKind::kPosesInFrame;
    }
    if (type == "automsgs.msgs.geometry_msgs.PoseStamped") {
        return FoxgloveKind::kPoseInFrame;
    }
    if (type == "automsgs.msgs.nav_msgs.Odometry") {
        return FoxgloveKind::kOdometry;
    }
    if (type == "automsgs.msgs.sensor_msgs.JointState") {
        return FoxgloveKind::kJointStates;
    }
    if (type == "automsgs.msgs.visualization_msgs.Marker" ||
        type == "automsgs.msgs.visualization_msgs.MarkerArray") {
        return FoxgloveKind::kSceneUpdate;
    }
    if (type == "autolink.proto.Log") {
        return FoxgloveKind::kLog;
    }
    return FoxgloveKind::kNone;
}

const Descriptor* FoxgloveDescriptor(FoxgloveKind kind) {
    return KindDescriptor(kind);
}

std::string FoxgloveSchemaBase64(FoxgloveKind kind) {
    const auto* descriptor = KindDescriptor(kind);
    if (!descriptor) {
        return {};
    }
    google::protobuf::FileDescriptorSet files;
    std::set<const google::protobuf::FileDescriptor*> seen;
    const auto append = [&](auto&& self,
                            const google::protobuf::FileDescriptor* file) -> void {
        if (!file || !seen.insert(file).second) {
            return;
        }
        for (int i = 0; i < file->dependency_count(); ++i) {
            self(self, file->dependency(i));
        }
        file->CopyTo(files.add_file());
    };
    append(append, descriptor->file());
    std::string bytes;
    files.SerializeToString(&bytes);
    return Base64Encode(bytes);
}

bool EncodeFoxglove(FoxgloveKind kind, const Message& source, std::string* out) {
    switch (kind) {
        case FoxgloveKind::kFrameTransforms:
            return EncodeTransforms(source, out);
        case FoxgloveKind::kPointCloud:
            return EncodePointCloud(source, out);
        case FoxgloveKind::kLaserScan:
            return EncodeLaser(source, out);
        case FoxgloveKind::kRawImage:
            return EncodeRawImage(source, out);
        case FoxgloveKind::kCompressedImage:
            return EncodeCompressedImage(source, out);
        case FoxgloveKind::kCameraCalibration:
            return EncodeCamera(source, out);
        case FoxgloveKind::kLocationFix:
            return EncodeFix(source, out);
        case FoxgloveKind::kGrid:
            return EncodeGrid(source, out);
        case FoxgloveKind::kPosesInFrame:
            return EncodePoses(source, out);
        case FoxgloveKind::kPoseInFrame:
            return EncodePose(source, out);
        case FoxgloveKind::kOdometry:
            return EncodeOdometry(source, out);
        case FoxgloveKind::kJointStates:
            return EncodeJoints(source, out);
        case FoxgloveKind::kSceneUpdate:
            return EncodeScene(
                source,
                source.GetDescriptor()->name() == "MarkerArray", out);
        case FoxgloveKind::kLog:
            return EncodeLog(source, out);
        case FoxgloveKind::kNone:
            return false;
    }
    return false;
}

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
