/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <string>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>

namespace autolink {
namespace tools {
namespace bridge {

enum class FoxgloveKind {
    kNone = 0,
    kFrameTransforms,
    kPointCloud,
    kLaserScan,
    kRawImage,
    kCompressedImage,
    kCameraCalibration,
    kLocationFix,
    kGrid,
    kPosesInFrame,
    kPoseInFrame,
    kOdometry,
    kJointStates,
    kSceneUpdate,
    kLog,
    kFrameTransform,
    kPoint3InFrame,
    kImageAnnotations,
    kRawAudio,
};

FoxgloveKind MatchFoxglove(const std::string& type);
const google::protobuf::Descriptor* FoxgloveDescriptor(FoxgloveKind kind);
std::string FoxgloveSchemaBase64(FoxgloveKind kind);
bool EncodeFoxglove(FoxgloveKind kind, const google::protobuf::Message& source,
                    std::string* out);

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
