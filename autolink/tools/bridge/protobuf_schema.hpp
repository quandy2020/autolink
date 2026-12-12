/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include <google/protobuf/dynamic_message.h>

namespace autolink {
namespace tools {
namespace bridge {

// Convert Autolink topology's ProtoDesc (or legacy FileDescriptorProto) to
// a serialized FileDescriptorSet in dependency order. An optional empty pool
// retains exactly these files for decoding messages described by the schema.
bool BuildDescriptorSet(
    const std::string& type, const std::string& description,
    std::string* schema,
    google::protobuf::DescriptorPool* descriptors = nullptr);

// A codec bound to one advertisement's descriptor, even if another channel
// uses the same fully qualified type name.
class ProtobufSchema
{
public:
    static constexpr size_t kMaxInlineDescriptorBytes = 64 * 1024;

    static std::shared_ptr<const ProtobufSchema> Create(
        const std::string& type, std::string description);
    static std::shared_ptr<const ProtobufSchema> CreateFromDescriptorSet(
        const std::string& type, const std::string& bytes);

    bool MatchesInlineDefinition(const ProtobufSchema& supplied) const;

    const std::string& Description() const {
        return description_;
    }
    const std::string& DescriptorSet() const {
        return descriptor_set_;
    }
    std::string JsonSchema() const;
    bool Validate(const std::string& bytes) const;
    bool EncodeJson(const std::string& json, std::string* bytes) const;
    bool DecodeJson(const std::string& bytes, std::string* json,
                    bool emit_defaults = false) const;
    std::unique_ptr<google::protobuf::Message> Parse(
        const std::string& bytes) const;

private:
    ProtobufSchema() = default;
    std::unique_ptr<google::protobuf::Message> NewMessage() const;

    google::protobuf::DescriptorPool pool_;
    google::protobuf::DynamicMessageFactory factory_{&pool_};
    const google::protobuf::Message* prototype_ = nullptr;
    std::string description_;
    std::string descriptor_set_;
};

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
