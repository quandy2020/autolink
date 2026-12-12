/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/bridge/protobuf_schema.hpp"

#include <algorithm>
#include <set>
#include <utility>
#include <vector>

#include <google/protobuf/util/json_util.h>

#include "autolink/message/protobuf_factory.hpp"

#include <google/protobuf/descriptor.h>
#include <google/protobuf/descriptor.pb.h>
#include <nlohmann/json.hpp>

#include "autolink/proto/proto_desc.pb.h"

namespace autolink {
namespace tools {
namespace bridge {
namespace {
using google::protobuf::Descriptor;
using google::protobuf::DescriptorPool;
using google::protobuf::FieldDescriptor;
using google::protobuf::FileDescriptor;
using google::protobuf::FileDescriptorProto;
using google::protobuf::FileDescriptorSet;
using Json = nlohmann::json;

const FileDescriptorProto* FindFile(const FileDescriptorSet& set,
                                    const std::string& name) {
    const auto& files = set.file();
    const auto it =
        std::find_if(files.begin(), files.end(),
                     [&](const auto& file) { return file.name() == name; });
    return it == files.end() ? nullptr : &*it;
}

bool AddFile(const FileDescriptorProto& file, DescriptorPool& pool,
             FileDescriptorSet& set) {
    if (file.name().empty()) {
        return false;
    }
    if (const auto* previous = FindFile(set, file.name())) {
        return previous->SerializeAsString() == file.SerializeAsString();
    }
    if (!pool.BuildFile(file)) {
        return false;
    }
    *set.add_file() = file;
    return true;
}

bool AddDescription(const proto::ProtoDesc& desc, DescriptorPool& pool,
                    FileDescriptorSet& set) {
    FileDescriptorProto file;
    if (!file.ParseFromString(desc.desc()) || file.name().empty()) {
        return false;
    }
    for (const auto& dependency : desc.dependencies()) {
        if (!AddDescription(dependency, pool, set)) {
            return false;
        }
    }
    return AddFile(file, pool, set);
}

bool LoadInlineFiles(const FileDescriptorSet& input, DescriptorPool& pool) {
    std::set<std::string> names;
    for (const auto& file : input.file()) {
        if (file.name().empty() || !names.insert(file.name()).second) {
            return false;
        }
    }
    while (!names.empty()) {
        const auto before = names.size();
        for (const auto& file : input.file()) {
            if (!names.count(file.name()) ||
                !std::all_of(file.dependency().begin(), file.dependency().end(),
                             [&](const auto& name) {
                                 return pool.FindFileByName(name);
                             })) {
                continue;
            }
            if (!pool.BuildFile(file)) {
                return false;
            }
            names.erase(file.name());
        }
        if (names.size() == before) {
            return false;
        }
    }
    return true;
}

bool CopyInlineDescription(const FileDescriptor& file, size_t& budget,
                           proto::ProtoDesc* description,
                           FileDescriptorSet& set) {
    FileDescriptorProto canonical;
    file.CopyTo(&canonical);
    // Each nested dependency carries its own copy in the topology format.
    // Reserve room for both length-prefixed fields before descending.
    const size_t cost = canonical.ByteSizeLong() + 16;
    if (cost > budget ||
        !canonical.SerializeToString(description->mutable_desc())) {
        return false;
    }
    budget -= cost;
    for (int index = 0; index < file.dependency_count(); ++index) {
        if (!CopyInlineDescription(*file.dependency(index), budget,
                                   description->add_dependencies(), set)) {
            return false;
        }
    }
    if (!FindFile(set, canonical.name())) {
        *set.add_file() = std::move(canonical);
    }
    return true;
}

// Describe the JSON emitted by the Protobuf serializer for this advertisement.
class JsonSchemaBuilder
{
public:
    explicit JsonSchemaBuilder(const Descriptor& root) : root_(root) {}

    std::string Build() {
        auto schema = WellKnown(root_);
        if (schema.is_null()) {
            schema = Object(root_);
        }
        // A type is queued before visiting its fields, so recursive references
        // are emitted without recursively walking the descriptor graph.
        for (size_t index = 0; index < pending_.size(); ++index) {
            const auto* type = pending_[index];
            definitions_[std::string(type->full_name())] = Object(*type);
        }
        schema["$schema"] = "https://json-schema.org/draft/2020-12/schema";
        schema["title"] = std::string(root_.full_name());
        if (!definitions_.empty()) {
            schema["$defs"] = std::move(definitions_);
        }
        return schema.dump();
    }

private:
    Json Object(const Descriptor& descriptor) {
        auto properties = Json::object();
        auto required = Json::array();
        for (int index = 0; index < descriptor.field_count(); ++index) {
            const auto& field = *descriptor.field(index);
            const auto name = std::string(field.json_name());
            if (field.is_map()) {
                const auto& value = *field.message_type()->map_value();
                properties[name] = {{"type", "object"},
                                    {"additionalProperties", Value(value)}};
            } else if (field.is_repeated()) {
                properties[name] = {{"type", "array"}, {"items", Value(field)}};
            } else {
                properties[name] = Value(field);
            }
            if (field.is_required()) {
                required.push_back(name);
            }
        }
        Json schema{{"type", "object"}, {"properties", std::move(properties)}};
        if (!required.empty()) {
            schema["required"] = std::move(required);
        }
        return schema;
    }

    Json Value(const FieldDescriptor& field) {
        switch (field.cpp_type()) {
            case FieldDescriptor::CPPTYPE_INT32:
                return {{"type", "integer"}};
            case FieldDescriptor::CPPTYPE_UINT32:
                return {{"type", "integer"}, {"minimum", 0}};
            case FieldDescriptor::CPPTYPE_INT64:
                return {{"type", "string"}, {"pattern", "^-?[0-9]+$"}};
            case FieldDescriptor::CPPTYPE_UINT64:
                return {{"type", "string"}, {"pattern", "^[0-9]+$"}};
            case FieldDescriptor::CPPTYPE_DOUBLE:
            case FieldDescriptor::CPPTYPE_FLOAT:
                return {
                    {"anyOf",
                     Json::array({{{"type", "number"}},
                                  {{"enum", Json::array({"NaN", "Infinity",
                                                         "-Infinity"})}}})}};
            case FieldDescriptor::CPPTYPE_BOOL:
                return {{"type", "boolean"}};
            case FieldDescriptor::CPPTYPE_STRING:
                if (field.type() == FieldDescriptor::TYPE_BYTES) {
                    return {{"type", "string"}, {"contentEncoding", "base64"}};
                }
                return {{"type", "string"}};
            case FieldDescriptor::CPPTYPE_ENUM: {
                const auto& type = *field.enum_type();
                if (type.full_name() == "google.protobuf.NullValue") {
                    return {{"type", "null"}};
                }
                auto names = Json::array();
                for (int index = 0; index < type.value_count(); ++index) {
                    names.push_back(std::string(type.value(index)->name()));
                }
                return {{"anyOf", Json::array({{{"enum", std::move(names)}},
                                               {{"type", "integer"}}})}};
            }
            case FieldDescriptor::CPPTYPE_MESSAGE: {
                const auto& type = *field.message_type();
                auto known = WellKnown(type);
                if (!known.is_null()) {
                    return known;
                }
                if (&type == &root_) {
                    return {{"$ref", "#"}};
                }
                const auto name = std::string(type.full_name());
                if (!definitions_.contains(name)) {
                    definitions_[name] = nullptr;
                    pending_.push_back(&type);
                }
                return {{"$ref", "#/$defs/" + name}};
            }
        }
        return Json::object();
    }

    Json WellKnown(const Descriptor& type) {
        switch (type.well_known_type()) {
            case Descriptor::WELLKNOWNTYPE_TIMESTAMP:
                return {{"type", "string"}, {"format", "date-time"}};
            case Descriptor::WELLKNOWNTYPE_DURATION:
            case Descriptor::WELLKNOWNTYPE_FIELDMASK:
                return {{"type", "string"}};
            case Descriptor::WELLKNOWNTYPE_STRUCT:
                return {{"type", "object"}};
            case Descriptor::WELLKNOWNTYPE_LISTVALUE:
                return {{"type", "array"}};
            case Descriptor::WELLKNOWNTYPE_VALUE:
                return Json::object();
            case Descriptor::WELLKNOWNTYPE_ANY:
                return {{"type", "object"},
                        {"properties", {{"@type", {{"type", "string"}}}}}};
            case Descriptor::WELLKNOWNTYPE_BOOLVALUE:
            case Descriptor::WELLKNOWNTYPE_BYTESVALUE:
            case Descriptor::WELLKNOWNTYPE_DOUBLEVALUE:
            case Descriptor::WELLKNOWNTYPE_FLOATVALUE:
            case Descriptor::WELLKNOWNTYPE_INT32VALUE:
            case Descriptor::WELLKNOWNTYPE_UINT32VALUE:
            case Descriptor::WELLKNOWNTYPE_INT64VALUE:
            case Descriptor::WELLKNOWNTYPE_UINT64VALUE:
            case Descriptor::WELLKNOWNTYPE_STRINGVALUE: {
                const auto* value = type.FindFieldByNumber(1);
                if (!value ||
                    value->cpp_type() == FieldDescriptor::CPPTYPE_MESSAGE) {
                    return Json::object();
                }
                return {{"anyOf",
                         Json::array({Value(*value), {{"type", "null"}}})}};
            }
            default:
                return nullptr;
        }
    }

    const Descriptor& root_;
    Json definitions_ = Json::object();
    std::vector<const Descriptor*> pending_;
};
}  // namespace

bool BuildDescriptorSet(const std::string& type, const std::string& description,
                        std::string* schema, DescriptorPool* descriptors) {
    if (description.empty()) {
        return false;
    }
    // The caller-owned pool must outlive messages compiled from its files.
    DescriptorPool scratch;
    auto& pool = descriptors ? *descriptors : scratch;
    FileDescriptorSet set;
    proto::ProtoDesc desc;
    FileDescriptorProto file;
    // The two messages share field 1. Probe its contents before interpreting
    // a legacy descriptor as a wrapped one.
    if (desc.ParseFromString(description) &&
        file.ParseFromString(desc.desc()) && !file.name().empty()) {
        if (!AddDescription(desc, pool, set)) {
            return false;
        }
    } else if (!file.ParseFromString(description) ||
               !AddFile(file, pool, set)) {
        return false;
    }
    return pool.FindMessageTypeByName(type) && set.SerializeToString(schema);
}

std::shared_ptr<const ProtobufSchema> ProtobufSchema::Create(
    const std::string& type, std::string description) {
    if (type.empty() || type == "autolink.message.RawMessage") {
        return nullptr;
    }
    if (description.empty()) {
        message::ProtobufFactory::Instance()->GetDescriptorString(type,
                                                                  &description);
    }
    auto schema = std::shared_ptr<ProtobufSchema>(new ProtobufSchema);
    if (!BuildDescriptorSet(type, description, &schema->descriptor_set_,
                            &schema->pool_)) {
        return nullptr;
    }
    const auto* descriptor = schema->pool_.FindMessageTypeByName(type);
    schema->prototype_ = schema->factory_.GetPrototype(descriptor);
    if (!schema->prototype_) {
        return nullptr;
    }
    schema->description_ = std::move(description);
    return schema;
}

std::shared_ptr<const ProtobufSchema> ProtobufSchema::CreateFromDescriptorSet(
    const std::string& type, const std::string& bytes) {
    if (type.empty() || type == "autolink.message.RawMessage" ||
        bytes.empty() || bytes.size() > kMaxInlineDescriptorBytes) {
        return nullptr;
    }
    FileDescriptorSet input;
    if (!input.ParseFromString(bytes) || input.file_size() == 0 ||
        input.file_size() > 64) {
        return nullptr;
    }
    auto schema = std::shared_ptr<ProtobufSchema>(new ProtobufSchema);
    if (!LoadInlineFiles(input, schema->pool_)) {
        return nullptr;
    }
    const auto* descriptor = schema->pool_.FindMessageTypeByName(type);
    proto::ProtoDesc description;
    FileDescriptorSet ordered;
    size_t budget = kMaxInlineDescriptorBytes;
    if (!descriptor ||
        !CopyInlineDescription(*descriptor->file(), budget, &description,
                               ordered) ||
        ordered.file_size() != input.file_size() ||
        !description.SerializeToString(&schema->description_) ||
        !ordered.SerializeToString(&schema->descriptor_set_)) {
        return nullptr;
    }
    schema->prototype_ = schema->factory_.GetPrototype(descriptor);
    return schema->prototype_ ? schema : nullptr;
}

bool ProtobufSchema::MatchesInlineDefinition(
    const ProtobufSchema& supplied) const {
    if (prototype_->GetDescriptor()->full_name() !=
        supplied.prototype_->GetDescriptor()->full_name()) {
        return false;
    }
    FileDescriptorSet files;
    if (!files.ParseFromString(supplied.descriptor_set_)) {
        return false;
    }
    for (const auto& file : files.file()) {
        const auto* known = pool_.FindFileByName(file.name());
        FileDescriptorProto canonical;
        if (!known) {
            return false;
        }
        known->CopyTo(&canonical);
        if (canonical.SerializeAsString() != file.SerializeAsString()) {
            return false;
        }
    }
    return true;
}

std::unique_ptr<google::protobuf::Message> ProtobufSchema::NewMessage() const {
    return std::unique_ptr<google::protobuf::Message>(prototype_->New());
}

bool ProtobufSchema::Validate(const std::string& bytes) const {
    return NewMessage()->ParseFromString(bytes);
}

std::string ProtobufSchema::JsonSchema() const {
    return JsonSchemaBuilder(*prototype_->GetDescriptor()).Build();
}

bool ProtobufSchema::EncodeJson(const std::string& json,
                                std::string* bytes) const {
    auto message = NewMessage();
    return google::protobuf::util::JsonStringToMessage(json, message.get())
               .ok() &&
           message->SerializeToString(bytes);
}

std::unique_ptr<google::protobuf::Message> ProtobufSchema::Parse(
    const std::string& bytes) const {
    auto message = NewMessage();
    if (!message->ParseFromString(bytes)) {
        return nullptr;
    }
    return message;
}

bool ProtobufSchema::DecodeJson(const std::string& bytes, std::string* json,
                                bool emit_defaults) const {
    auto message = NewMessage();
    google::protobuf::util::JsonPrintOptions options;
#if GOOGLE_PROTOBUF_VERSION >= 4026000
    options.always_print_fields_with_no_presence = emit_defaults;
#else
    options.always_print_primitive_fields = emit_defaults;
#endif
    return message->ParseFromString(bytes) &&
           google::protobuf::util::MessageToJsonString(*message, json, options)
               .ok();
}

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
