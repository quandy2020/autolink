/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/bridge/autolink_control.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "autolink/common/types.hpp"
#include "autolink/message/raw_message.hpp"
#include "autolink/node/node.hpp"
#include "autolink/parameter/parameter_service_names.hpp"
#include "autolink/proto/parameter.pb.h"
#include "autolink/service_discovery/topology_manager.hpp"
#include "autolink/tools/bridge/base64.hpp"
#include "autolink/tools/bridge/protobuf_schema.hpp"
#include "autolink/tools/bridge/wire_encoding.hpp"
#include "autolink/tools/cli/proto_json.hpp"

namespace autolink {
namespace tools {
namespace bridge {
namespace {

using Json = nlohmann::json;
using RawMessage = message::RawMessage;
using RoleAttributes = proto::RoleAttributes;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr char kRawType[] = "autolink.message.RawMessage";
constexpr size_t kMaxAssetBytes = 8 * 1024 * 1024;
constexpr size_t kAssetReadChunkBytes = 1024 * 1024;
constexpr size_t kMaxAssetUriBytes = 4096;
constexpr uint64_t kMaxAssetOffset = 9'007'199'254'740'991;
constexpr size_t kMaxPayloadBytes = 16 * 1024 * 1024;
constexpr size_t kServicePageTarget = 1024 * 1024;
// A uint32 service ID takes at most ten digits and a comma.
constexpr size_t kServiceRemovalPageLimit = (kServicePageTarget - 64) / 11;
constexpr auto kServiceListRefreshInterval = 100ms;
constexpr size_t kMaxParameterWatches = 64;
constexpr size_t kMaxParameterNameBytes = 32 * 1024;
constexpr size_t kMaxParameterEntryBytes = 256 * 1024;
constexpr size_t kParameterResponseBudget = 8 * 1024 * 1024;
constexpr size_t kMaxPublications = 16;
constexpr auto kParameterBatchBudget = 2s;
constexpr auto kParameterPollBudget = 1100ms;
constexpr auto kParameterPollNodeBudget = 350ms;
constexpr size_t kParameterPollNodesPerRound = 4;

Json Error(std::string message) {
    return {{"op", "status"}, {"level", 2}, {"message", std::move(message)}};
}

bool EndsWith(std::string_view value, std::string_view suffix) {
    return value.size() >= suffix.size() &&
           value.substr(value.size() - suffix.size()) == suffix;
}

class Allowlist
{
public:
    explicit Allowlist(const std::vector<std::string>& rules) {
        for (const auto& rule : rules) {
            rules_.emplace_back(rule, std::regex::optimize);
        }
    }

    bool Allows(const std::string& value) const {
        return !value.empty() && value.size() <= 1024 &&
               std::any_of(rules_.begin(), rules_.end(), [&](const auto& rule) {
                   return std::regex_match(value, rule);
               });
    }

    bool Enabled() const {
        return !rules_.empty();
    }

private:
    std::vector<std::regex> rules_;
};

class Fd
{
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() {
        Reset();
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int Get() const {
        return fd_;
    }
    void Reset(int fd = -1) {
        if (fd_ >= 0) {
            close(fd_);
        }
        fd_ = fd;
    }

private:
    int fd_;
};

struct AssetRange {
    uint64_t offset;
    size_t length;
};

constexpr char kAssetUnavailable[] = "Asset is unavailable or not allowed";
constexpr char kAssetCancelled[] = "Asset request cancelled";

std::string AssetVersion(const struct stat& info) {
#ifdef __APPLE__
    const auto& modified = info.st_mtimespec;
    const auto& changed = info.st_ctimespec;
#else
    const auto& modified = info.st_mtim;
    const auto& changed = info.st_ctim;
#endif
    return std::to_string(info.st_dev) + ":" + std::to_string(info.st_ino) +
           ":" + std::to_string(info.st_size) + ":" +
           std::to_string(modified.tv_sec) + ":" +
           std::to_string(modified.tv_nsec) + ":" +
           std::to_string(changed.tv_sec) + ":" +
           std::to_string(changed.tv_nsec);
}

const char* ReadAsset(int root, std::string_view uri,
                      const std::optional<AssetRange>& range,
                      std::string_view if_version,
                      const std::atomic<bool>& cancelled, uint64_t* total_size,
                      std::string* version, std::string* output) {
    constexpr std::string_view asset_prefix = "asset://";
    constexpr std::string_view package_prefix = "package://";
    if (uri.substr(0, asset_prefix.size()) == asset_prefix) {
        uri.remove_prefix(asset_prefix.size());
    } else if (uri.substr(0, package_prefix.size()) == package_prefix) {
        uri.remove_prefix(package_prefix.size());
        const auto separator = uri.find('/');
        const auto package = uri.substr(0, separator);
        const auto valid = package.find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-");
        if (separator == std::string_view::npos || package.empty() ||
            valid != std::string_view::npos) {
            return kAssetUnavailable;
        }
    } else {
        return kAssetUnavailable;
    }
    Fd dir;
    Fd file;
    while (!cancelled.load(std::memory_order_relaxed)) {
        const auto separator = uri.find('/');
        const auto name = uri.substr(0, separator);
        if (name.empty() || name == "." || name == "..") {
            return kAssetUnavailable;
        }
        const int parent = dir.Get() < 0 ? root : dir.Get();
        const auto part = std::string(name);
        if (separator == std::string_view::npos) {
            file.Reset(openat(parent, part.c_str(),
                              O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
            break;
        }
        const int next =
            openat(parent, part.c_str(),
                   O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY);
        if (next < 0) {
            return kAssetUnavailable;
        }
        dir.Reset(next);
        uri.remove_prefix(separator + 1);
    }
    if (cancelled.load(std::memory_order_relaxed)) {
        return kAssetCancelled;
    }
    struct stat info{};
    if (file.Get() < 0 || fstat(file.Get(), &info) != 0 ||
        !S_ISREG(info.st_mode) || info.st_size < 0) {
        return kAssetUnavailable;
    }
    constexpr const char* kVersionChanged = "Asset version changed";
    *version = AssetVersion(info);
    if (!if_version.empty() && if_version != std::string_view(*version)) {
        return kVersionChanged;
    }
    const auto size = static_cast<uint64_t>(info.st_size);
    const auto start = range ? range->offset : 0;
    if (start > size || size > (range ? kMaxAssetOffset : kMaxAssetBytes)) {
        return kAssetUnavailable;
    }
    *total_size = size;
    const auto count = static_cast<size_t>(
        range ? std::min<uint64_t>(range->length, size - start) : size);
    // Binary replies already contain the frame header. Fill the payload in place.
    const auto prefix_size = output->size();
    output->resize(prefix_size + count);
    size_t offset = 0;
    while (offset < count && !cancelled.load(std::memory_order_relaxed)) {
        const auto received =
            pread(file.Get(), output->data() + prefix_size + offset,
                  std::min(count - offset, kAssetReadChunkBytes),
                  static_cast<off_t>(start + offset));
        if (received < 0 && errno == EINTR) {
            continue;
        }
        if (received <= 0) {
            break;
        }
        offset += static_cast<size_t>(received);
    }
    if (cancelled.load(std::memory_order_relaxed)) {
        return kAssetCancelled;
    }
    if (fstat(file.Get(), &info) != 0) {
        return kAssetUnavailable;
    }
    if (AssetVersion(info) != *version) {
        return kVersionChanged;
    }
    return offset == count ? nullptr : kAssetUnavailable;
}

struct Schema {
    std::string type;
    std::string desc;

    Json Describe(const ProtobufSchema& codec) const {
        return {{"encoding", "protobuf"},
                {"schemaName", type},
                {"schemaEncoding", "protobuf"},
                {"schema", Base64Encode(codec.DescriptorSet())}};
    }
};

Schema FindSchema(const std::vector<RoleAttributes>& roles) {
    Schema schema;
    for (const auto& role : roles) {
        if (role.message_type().empty() || role.message_type() == kRawType) {
            continue;
        }
        if (!schema.type.empty() &&
            (schema.type != role.message_type() ||
             (!schema.desc.empty() && !role.proto_desc().empty() &&
              schema.desc != role.proto_desc()))) {
            return {};
        }
        schema.type = role.message_type();
        if (!role.proto_desc().empty()) {
            schema.desc = role.proto_desc();
        }
    }
    return schema;
}

struct ServiceSchemas {
    Schema request;
    Schema response;
};

bool SameServiceSchemas(const ServiceSchemas& a, const ServiceSchemas& b) {
    return a.request.type == b.request.type &&
           a.request.desc == b.request.desc &&
           a.response.type == b.response.type &&
           a.response.desc == b.response.desc;
}

ServiceSchemas FindServiceSchemas(const std::string& name) {
    auto topology = service_discovery::TopologyManager::Instance();
    std::vector<RoleAttributes> readers, writers;
    topology->channel_manager()->GetReadersOfChannel(
        name + SRV_CHANNEL_REQ_SUFFIX, &readers);
    topology->channel_manager()->GetWritersOfChannel(
        name + SRV_CHANNEL_RES_SUFFIX, &writers);
    return {FindSchema(readers), FindSchema(writers)};
}

template <typename Request, typename Response>
std::shared_ptr<Response> Call(
    const std::shared_ptr<Node>& node, const std::string& service,
    std::shared_ptr<Request> request,
    Clock::time_point deadline = Clock::time_point::max(),
    bool* timed_out = nullptr, const std::atomic<bool>* cancelled = nullptr) {
    const auto is_cancelled = [cancelled] {
        return cancelled && cancelled->load(std::memory_order_relaxed);
    };
    // One-shot calls retire pending requests and transport endpoints on return.
    if (Clock::now() >= deadline || is_cancelled()) {
        return nullptr;
    }
    Client<Request, Response> client(node->Name(), service);
    if (!client.Init()) {
        return nullptr;
    }
    const auto ready_start = Clock::now();
    const auto ready_wait =
        std::min(deadline, ready_start + 100ms) - ready_start;
    if (ready_wait <= Clock::duration::zero() ||
        !client.WaitForService(
            std::chrono::duration_cast<std::chrono::nanoseconds>(ready_wait))) {
        return nullptr;
    }
    const auto send_start = Clock::now();
    const auto response_deadline = std::min(deadline, send_start + 1s);
    if (response_deadline <= send_start || is_cancelled()) {
        return nullptr;
    }
    auto future = client.AsyncSendRequest(std::move(request));
    if (!future.valid()) {
        return nullptr;
    }
    while (!is_cancelled()) {
        const auto wake_at = cancelled
                                 ? std::min(response_deadline, Clock::now() + 25ms)
                                 : response_deadline;
        const auto status = future.wait_until(wake_at);
        if (status == std::future_status::ready) {
            return future.get();
        }
        if (status != std::future_status::timeout || wake_at == response_deadline) {
            if (timed_out) {
                *timed_out = status == std::future_status::timeout;
            }
            break;
        }
    }
    return nullptr;
}

Json ParameterValue(const std::string& full_name, const proto::Param& value) {
    Json result{{"name", full_name}};
    switch (value.type()) {
        case proto::BOOL:
            result["value"] = value.bool_value();
            break;
        case proto::INT: {
            constexpr int64_t max_exact_json_integer = 9'007'199'254'740'991;
            const auto number = value.int_value();
            if (number < -max_exact_json_integer ||
                number > max_exact_json_integer) {
                result["type"] = "int64";
                result["value"] = std::to_string(number);
            } else {
                result["value"] = number;
            }
            break;
        }
        case proto::DOUBLE: {
            const double number = value.double_value();
            result["type"] = "float64";
            if (std::isnan(number)) {
                result["value"] = "NaN";
            } else if (std::isinf(number)) {
                result["value"] = number < 0 ? "-Infinity" : "Infinity";
            } else if (number == 0 && std::signbit(number)) {
                result["value"] = "-0";
            } else {
                result["value"] = number;
            }
            break;
        }
        case proto::STRING:
            result["value"] = value.string_value();
            break;
        case proto::PROTOBUF:
            result["type"] = "protobuf";
            result["schemaName"] = value.type_name();
            result["value"] = Base64Encode(value.string_value());
            break;
        default:
            result["value"] = nullptr;
            break;
    }
    return result;
}

struct EncodedParameter {
    Json item;
    size_t bytes;
};

EncodedParameter EncodeParameter(const std::string& name,
                                 const proto::Param& value) {
    const auto size = [](const Json& item) {
        return item.dump(-1, ' ', false, Json::error_handler_t::replace).size();
    };
    if (value.string_value().size() <= kMaxParameterEntryBytes &&
        value.type_name().size() <= kMaxParameterEntryBytes) {
        auto item = ParameterValue(name, value);
        const auto bytes = size(item);
        if (bytes <= kMaxParameterEntryBytes) {
            return {std::move(item), bytes};
        }
    }
    // A bounded name leaves room for the error even with JSON escaping.
    Json item{{"name", name},
              {"value", nullptr},
              {"error", "Parameter value exceeds the bridge response limit"}};
    const auto bytes = size(item);
    return {std::move(item), bytes};
}

std::shared_ptr<const std::string> ParameterUpdatePayload(Json values) {
    const Json update{{"op", "parameterValues"},
                      {"parameters", std::move(values)}};
    return std::make_shared<const std::string>(
        update.dump(-1, ' ', false, Json::error_handler_t::replace));
}

bool AssignParameter(const Json& item, proto::Param* value) {
    const auto& input = item.at("value");
    const auto type = item.value("type", "");
    if (type == "protobuf") {
        Schema schema;
        schema.type = item.at("schemaName").get<std::string>();
        std::string bytes;
        const auto codec = ProtobufSchema::Create(schema.type, {});
        if (!codec || !input.is_string() ||
            !Base64Decode(input.get_ref<const std::string&>(), &bytes) ||
            bytes.size() > kMaxPayloadBytes || !codec->Validate(bytes)) {
            return false;
        }
        value->set_type(proto::PROTOBUF);
        value->set_type_name(schema.type);
        value->set_proto_desc(codec->Description());
        value->set_string_value(std::move(bytes));
    } else if (input.is_boolean() && (type.empty() || type == "bool")) {
        value->set_type(proto::BOOL);
        value->set_type_name("bool");
        value->set_bool_value(input.get<bool>());
    } else if ((input.is_number_integer() && type.empty()) || type == "int64") {
        int64_t number;
        if (input.is_string()) {
            const auto& text = input.get_ref<const std::string&>();
            const auto* end = text.data() + text.size();
            const auto parsed = std::from_chars(text.data(), end, number);
            if (parsed.ec != std::errc{} || parsed.ptr != end) {
                return false;
            }
        } else {
            if (!input.is_number_integer() ||
                (input.is_number_unsigned() &&
                 input.get<uint64_t>() >
                     static_cast<uint64_t>(
                         std::numeric_limits<int64_t>::max()))) {
                return false;
            }
            number = input.get<int64_t>();
        }
        value->set_type(proto::INT);
        value->set_type_name("int");
        value->set_int_value(number);
    } else if ((input.is_number_float() && type.empty()) || type == "float64") {
        double number;
        if (input.is_number()) {
            number = input.get<double>();
        } else if (input == "NaN") {
            number = std::numeric_limits<double>::quiet_NaN();
        } else if (input == "Infinity" || input == "-Infinity") {
            number = input == "Infinity"
                         ? std::numeric_limits<double>::infinity()
                         : -std::numeric_limits<double>::infinity();
        } else if (input == "-0") {
            number = -0.0;
        } else {
            return false;
        }
        value->set_type(proto::DOUBLE);
        value->set_type_name("double");
        value->set_double_value(number);
    } else if (input.is_string() && (type.empty() || type == "string")) {
        value->set_type(proto::STRING);
        value->set_type_name("string");
        value->set_string_value(input.get<std::string>());
    } else {
        return false;
    }
    return true;
}

// Node names can contain slashes. Match a known parameter server's prefix
// before interpreting the suffix as the parameter name.
using ParameterNodes = std::set<std::string>;

ParameterNodes FindParameterNodes() {
    std::vector<RoleAttributes> servers;
    service_discovery::TopologyManager::Instance()
        ->service_manager()
        ->GetServers(&servers);
    ParameterNodes result;
    for (const auto& server : servers) {
        const auto& name = server.node_name();
        if (!name.empty() &&
            server.service_name() ==
                FixParameterServiceName(name, LIST_PARAMETERS_SERVICE_NAME)) {
            result.insert(name);
        }
    }
    return result;
}

std::string ParameterNode(const ParameterNodes& nodes,
                          const std::string& name) {
    size_t slash = name.rfind('/');
    while (slash != std::string::npos && slash > 0) {
        const auto node = name.substr(0, slash);
        if (slash + 1 < name.size() && nodes.count(node)) {
            return node;
        }
        slash = name.rfind('/', slash - 1);
    }
    return {};
}

uint32_t PositiveUint32(const Json& value) {
    if (!value.is_number_unsigned() ||
        value.get<uint64_t>() > std::numeric_limits<uint32_t>::max()) {
        return 0;
    }
    return value.get<uint32_t>();
}

uint32_t PublicationId(const Json& request, const char* field) {
    const auto value = request.find(field);
    return value == request.end() ? 0 : PositiveUint32(*value);
}

std::vector<RoleAttributes> TopicEndpoints(const std::string& topic) {
    auto manager =
        service_discovery::TopologyManager::Instance()->channel_manager();
    std::vector<RoleAttributes> endpoints, readers;
    manager->GetWritersOfChannel(topic, &endpoints);
    manager->GetReadersOfChannel(topic, &readers);
    endpoints.insert(endpoints.end(), std::make_move_iterator(readers.begin()),
                     std::make_move_iterator(readers.end()));
    return endpoints;
}

class AutolinkControl final : public ControlBackend
{
public:
    AutolinkControl(const BridgeOptions& options, std::shared_ptr<Node> node)
        : node_(std::move(node)),
          publish_(options.client_topic_whitelist),
          services_(options.call_service_whitelist),
          parameters_(options.parameter_whitelist),
          assets_(options.asset_uri_allowlist),
          readable_(options.allow_parameter_read),
          subscribable_(options.allow_parameter_subscribe),
          writable_(options.allow_parameter_write),
          raw_publish_(options.allow_raw_publish),
          restrict_parameter_rpc_(!options.capabilities.empty()) {
        if (!options.descriptor_set.empty() &&
            !RegisterDescriptorSetFile(options.descriptor_set, nullptr)) {
            throw std::runtime_error("Cannot load the bridge descriptor set");
        }
        if (!options.asset_root.empty()) {
            root_.Reset(open(options.asset_root.c_str(),
                             O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
            if (root_.Get() < 0) {
                throw std::runtime_error("Cannot open the bridge asset root");
            }
        }
    }

    Json Handle(ClientId client, const Json& request, std::string binary,
                Clock::time_point deadline, const std::atomic<bool>* cancelled,
                std::string* binary_reply,
                std::vector<ControlReply>* notices) override;
    Json FetchAsset(const Json& request,
                    const std::atomic<bool>& cancelled,
                    std::string* binary_reply) const override;
    void PruneClients(const std::unordered_set<ClientId>& connected) override;
    std::vector<ControlReply> Poll(
        const std::unordered_set<ClientId>& connected) override;

private:
    struct Publication {
        std::string encoding;
        std::shared_ptr<const ProtobufSchema> codec;
        std::shared_ptr<Writer<RawMessage>> writer;
    };

    struct ServiceEntry {
        uint32_t id;
        ServiceSchemas source;
        Json description;
        size_t description_bytes;
        std::shared_ptr<const ProtobufSchema> request;
        std::shared_ptr<const ProtobufSchema> response;
    };

    using ServiceCatalog = std::map<std::string, ServiceEntry>;

    struct ClientState {
        std::set<uint32_t> announced_services;
        uint64_t service_catalog_revision = 0;
        std::map<uint32_t, Publication> publications;
        std::map<std::string, std::shared_ptr<const Json>> watched;
    };

    Json ChangePublications(ClientState& client, const Json& request,
                            bool advertise);
    const char* AddPublication(ClientState& client, uint32_t id,
                               const Json& request);
    Json Publish(ClientState& client, const Json& request, std::string binary,
                 const std::atomic<bool>* cancelled);
    void RefreshServices();
    Json ListServices(const Json& request);
    Json CallService(const Json& request, std::string binary,
                     Clock::time_point deadline,
                     const std::atomic<bool>* cancelled,
                     std::string* binary_reply);
    Json GetParameters(const Json& request, Clock::time_point deadline,
                       const std::atomic<bool>* cancelled);
    Json SetParameters(const Json& request, Clock::time_point deadline,
                       std::vector<ControlReply>* notices);
    void NotifyParameterWrite(const std::string& name, const proto::Param* value,
                              std::vector<ControlReply>* notices);
    Json WatchParameters(ClientState& client, const Json& request,
                         bool subscribe, Clock::time_point deadline,
                         const std::atomic<bool>* cancelled);
    std::shared_ptr<proto::Params> ReadParameters(
        const std::string& node, Clock::time_point deadline,
        const std::atomic<bool>* cancelled = nullptr);
    std::shared_ptr<proto::Param> ReadParameter(
        const std::string& node, const std::string& name, Clock::time_point deadline,
        const std::atomic<bool>* cancelled = nullptr);
    // False means a node failed, the deadline passed, or the visitor stopped.
    bool VisitParameters(const std::set<std::string>& names,
                         Clock::time_point deadline,
                         const std::atomic<bool>* cancelled,
                         const std::function<bool(const std::string&,
                                                  const proto::Param&)>& visit);

    std::shared_ptr<Node> node_;
    Allowlist publish_, services_, parameters_, assets_;
    bool readable_, subscribable_, writable_, raw_publish_,
        restrict_parameter_rpc_;
    Fd root_;
    std::map<ClientId, ClientState> clients_;
    ServiceCatalog service_catalog_;
    // Only entries with a wire description are addressable by service ID.
    std::map<uint32_t, ServiceCatalog::const_iterator> advertised_services_;
    uint64_t service_catalog_revision_ = 1;
    Clock::time_point next_service_list_refresh_{};
    uint32_t next_service_id_ = 1;
    std::string last_watch_node_;
};

Json AutolinkControl::ChangePublications(ClientState& client,
                                         const Json& request, bool advertise) {
    if (advertise && !publish_.Enabled()) {
        return Error("Client publishing is disabled");
    }
    const auto op =
        advertise ? "clientAdvertiseResult" : "clientUnadvertiseResult";
    const auto batch = request.find(advertise ? "channels" : "channelIds");
    if (batch == request.end()) {
        const auto id = PublicationId(request, "channelId");
        if (!id) {
            return Error("Invalid channel ID");
        }
        if (!advertise) {
            return {{"op", op}, {"ok", client.publications.erase(id) != 0}};
        }
        if (const auto* error = AddPublication(client, id, request)) {
            return Error(error);
        }
        return {{"op", op}, {"ok", true}, {"channelId", id}};
    }
    if (request.contains("channelId") || !batch->is_array() ||
        batch->size() > kMaxPublications) {
        return Error("Expected up to 16 channels in the publication batch");
    }
    bool ok = true;
    auto results = Json::array();
    for (const auto& item : *batch) {
        const auto id =
            advertise ? PublicationId(item, "id") : PositiveUint32(item);
        const char* error = nullptr;
        if (!id) {
            error = "Invalid channel ID";
        } else if (advertise) {
            error = AddPublication(client, id, item);
        } else if (!client.publications.erase(id)) {
            error = "Channel was not advertised by this client";
        }
        Json result{{"ok", error == nullptr}};
        if (id) {
            result["channelId"] = id;
        }
        if (error) {
            result["message"] = error;
            ok = false;
        }
        results.push_back(std::move(result));
    }
    return {{"op", op}, {"ok", ok}, {"results", std::move(results)}};
}

const char* AutolinkControl::AddPublication(ClientState& client, uint32_t id,
                                            const Json& request) {
    if (client.publications.count(id)) {
        return "Channel ID already advertised by this client";
    }
    if (client.publications.size() >= kMaxPublications) {
        return "Client publication limit reached";
    }
    const auto topic_field = request.find("topic");
    const auto type_field = request.find("schemaName");
    const auto encoding_field = request.find("encoding");
    if (topic_field == request.end() || !topic_field->is_string() ||
        type_field == request.end() || !type_field->is_string() ||
        (encoding_field != request.end() && !encoding_field->is_string())) {
        return "Invalid publication topic, schema or encoding";
    }
    auto topic = common::GlobalData::CanonicalChannelName(
        topic_field->get_ref<const std::string&>());
    if (!publish_.Allows(topic) || EndsWith(topic, SRV_CHANNEL_REQ_SUFFIX) ||
        EndsWith(topic, SRV_CHANNEL_RES_SUFFIX)) {
        return "Publication topic is not allowed";
    }
    const auto encoding = request.value("encoding", "protobuf");
    const bool raw = encoding == "raw";
    if (raw && !raw_publish_) {
        return "Raw publishing is disabled";
    }
    if (!raw && encoding != "protobuf" && encoding != "json") {
        return "Only protobuf and json are supported";
    }
    const auto& type = type_field->get_ref<const std::string&>();
    if (raw && type != kRawType) {
        return "Raw publishing requires the native RawMessage type";
    }
    const auto endpoints = TopicEndpoints(topic);
    auto schema = raw ? Schema{} : FindSchema(endpoints);
    // Reject ambiguous endpoints as well as a known type mismatch.
    for (const auto& role : endpoints) {
        if (!role.message_type().empty() && role.message_type() != kRawType &&
            (schema.type.empty() || role.message_type() != type)) {
            return "Publication schema conflicts with channel endpoints";
        }
    }
    auto codec =
        raw ? nullptr : ProtobufSchema::Create(type, std::move(schema.desc));
    const auto supplied_schema = request.find("schema");
    const auto schema_encoding = request.find("schemaEncoding");
    if (raw) {
        if (schema_encoding != request.end() ||
            (supplied_schema != request.end() && *supplied_schema != "")) {
            return "Raw publishing does not accept a schema";
        }
    } else if (supplied_schema != request.end() ||
               schema_encoding != request.end()) {
        if (supplied_schema == request.end() || !supplied_schema->is_string() ||
            (schema_encoding != request.end() &&
             *schema_encoding != "protobuf")) {
            return "Expected a Base64 protobuf FileDescriptorSet";
        }
        const auto& input = supplied_schema->get_ref<const std::string&>();
        constexpr auto max_encoded =
            4 * ((ProtobufSchema::kMaxInlineDescriptorBytes + 2) / 3);
        std::string bytes;
        if (input.size() > max_encoded || !Base64Decode(input, &bytes)) {
            return "Invalid or oversized inline publication schema";
        }
        const auto supplied =
            ProtobufSchema::CreateFromDescriptorSet(type, bytes);
        if (!supplied) {
            return "Invalid or oversized inline publication schema";
        }
        if (codec && !codec->MatchesInlineDefinition(*supplied)) {
            return "Inline publication schema conflicts with the known "
                   "definition";
        }
        if (!codec && schema.type.empty()) {
            codec = supplied;
        }
    }
    if (!raw && !codec) {
        return "Publication schema is unavailable";
    }
    RoleAttributes attributes;
    attributes.set_channel_name(topic);
    attributes.set_message_type(type);
    if (codec) {
        attributes.set_proto_desc(codec->Description());
    }
    auto writer = node_->CreateWriter<RawMessage>(attributes);
    if (!writer) {
        return "Cannot create the channel writer";
    }
    client.publications.emplace(
        id, Publication{encoding, std::move(codec), std::move(writer)});
    return nullptr;
}

Json AutolinkControl::Publish(ClientState& client, const Json& request,
                              std::string binary,
                              const std::atomic<bool>* cancelled) {
    if (cancelled && cancelled->load(std::memory_order_relaxed)) {
        return {};
    }
    const auto id = PublicationId(request, "channelId");
    if (!id) {
        return Error("Invalid channel ID");
    }
    const auto it = client.publications.find(id);
    if (it == client.publications.end()) {
        return Error("Channel was not advertised by this client");
    }
    const auto& publication = it->second;
    std::string bytes;
    if (publication.encoding == "json") {
        const auto json = request.contains("value") ? request["value"].dump()
                                                    : std::move(binary);
        if (!publication.codec->EncodeJson(json, &bytes) ||
            bytes.size() > kMaxPayloadBytes) {
            return Error("Invalid JSON topic message");
        }
    } else {
        const bool raw = publication.encoding == "raw";
        const char* invalid = raw ? "Invalid raw topic message"
                                  : "Invalid protobuf topic message";
        if (request.contains("data")) {
            if (!request["data"].is_string() ||
                !Base64Decode(request["data"].get_ref<const std::string&>(),
                              &bytes)) {
                return Error(invalid);
            }
        } else {
            if (raw && !request.value("binaryPublication", false)) {
                return Error(invalid);
            }
            bytes = std::move(binary);
        }
        if (bytes.size() > kMaxPayloadBytes ||
            (!raw && !publication.codec->Validate(bytes))) {
            return Error(invalid);
        }
        if (raw) {
            const auto endpoints =
                TopicEndpoints(publication.writer->GetChannelName());
            if (std::any_of(endpoints.begin(), endpoints.end(),
                            [](const auto& role) {
                                return !role.message_type().empty() &&
                                       role.message_type() != kRawType;
                            })) {
                return Error(
                    "Publication schema conflicts with channel endpoints");
            }
        }
    }
    auto payload = std::make_shared<RawMessage>();
    payload->message = std::move(bytes);
    if (cancelled && cancelled->load(std::memory_order_relaxed)) {
        return {};
    }
    if (!publication.writer->Write(payload)) {
        return Error("Topic write failed");
    }
    return request.contains("id") ? Json{{"op", "publishResult"}, {"ok", true}}
                                  : Json{};
}

void AutolinkControl::RefreshServices() {
    std::vector<RoleAttributes> servers;
    service_discovery::TopologyManager::Instance()
        ->service_manager()
        ->GetServers(&servers);
    std::set<std::string> seen;
    const auto erase_service = [&](ServiceCatalog::iterator entry) {
        if (advertised_services_.erase(entry->second.id)) {
            ++service_catalog_revision_;
        }
        return service_catalog_.erase(entry);
    };
    for (const auto& server : servers) {
        const auto& name = server.service_name();
        if (restrict_parameter_rpc_ &&
            (name == FixParameterServiceName(server.node_name(),
                                             GET_PARAMETER_SERVICE_NAME) ||
             name == FixParameterServiceName(server.node_name(),
                                             LIST_PARAMETERS_SERVICE_NAME) ||
             name == FixParameterServiceName(server.node_name(),
                                             SET_PARAMETER_SERVICE_NAME) ||
             name == FixParameterServiceName(server.node_name(),
                                             UNSET_PARAMETER_SERVICE_NAME))) {
            continue;
        }
        if (!services_.Allows(name) || !seen.insert(name).second) {
            continue;
        }
        auto source = FindServiceSchemas(name);
        auto old = service_catalog_.find(name);
        if (old != service_catalog_.end()) {
            if (SameServiceSchemas(source, old->second.source)) {
                continue;
            }
            erase_service(old);
        }
        if (next_service_id_ == 0) {
            continue;
        }
        auto request =
            ProtobufSchema::Create(source.request.type, source.request.desc);
        auto response =
            ProtobufSchema::Create(source.response.type, source.response.desc);
        if (!request || !response) {
            continue;
        }
        const auto id = next_service_id_++;
        Json description{{"id", id},
                         {"name", name},
                         {"request", source.request.Describe(*request)},
                         {"response", source.response.Describe(*response)}};
        const auto description_bytes = description.dump().size();
        if (description_bytes > kMaxPayloadBytes) {
            LOG(WARNING)
                << "Bridge service description exceeds the frame budget: "
                << name;
            description = nullptr;
        }
        const auto entry = service_catalog_
                               .emplace(name, ServiceEntry{
                                   id, std::move(source), std::move(description),
                                   description_bytes, std::move(request),
                                   std::move(response)})
                               .first;
        if (!entry->second.description.is_null()) {
            try {
                advertised_services_.emplace(id, entry);
            } catch (...) {
                service_catalog_.erase(entry);
                throw;
            }
            ++service_catalog_revision_;
        }
    }
    for (auto it = service_catalog_.begin(); it != service_catalog_.end();) {
        if (!seen.count(it->first)) {
            it = erase_service(it);
        } else {
            ++it;
        }
    }
    next_service_list_refresh_ = Clock::now() + kServiceListRefreshInterval;
}

Json AutolinkControl::ListServices(const Json& request) {
    if (!services_.Enabled()) {
        return Error("Service calls are disabled");
    }
    const auto cursor = request.find("afterServiceId");
    const auto after = cursor == request.end() ? 0 : PositiveUint32(*cursor);
    if (cursor != request.end() && after == 0) {
        return Error("Invalid service catalog cursor");
    }
    const auto limit_field = request.find("limit");
    const auto limit = limit_field == request.end()
                           ? std::numeric_limits<uint32_t>::max()
                           : PositiveUint32(*limit_field);
    if (limit == 0) {
        return Error("Invalid service catalog limit");
    }
    // Consecutive pages can share a discovery scan. Calls still verify schemas.
    if (Clock::now() >= next_service_list_refresh_) {
        RefreshServices();
    }
    auto output = Json::array();
    size_t bytes = 0;
    auto next = advertised_services_.upper_bound(after);
    uint32_t last = after;
    for (; next != advertised_services_.end(); ++next) {
        const auto& service = next->second->second;
        if (!output.empty() &&
            (output.size() == limit ||
             bytes + service.description_bytes + 1 > kServicePageTarget)) {
            break;
        }
        output.push_back(service.description);
        bytes += service.description_bytes + 1;
        last = next->first;
    }
    Json reply{{"op", "serviceCatalog"}, {"services", std::move(output)}};
    if (next != advertised_services_.end()) {
        reply["nextAfterServiceId"] = last;
    }
    return reply;
}

Json AutolinkControl::CallService(const Json& request, std::string binary,
                                  Clock::time_point deadline,
                                  const std::atomic<bool>* cancelled,
                                  std::string* binary_reply) {
    if (cancelled && cancelled->load(std::memory_order_relaxed)) {
        return {};
    }
    const bool is_binary = request.value("binary", false);
    std::string name;
    const ServiceEntry* advertised = nullptr;
    uint32_t service_id = 0;
    uint32_t call_id = 0;
    if (is_binary) {
        service_id = request.at("serviceId").get<uint32_t>();
        call_id = request.at("callId").get<uint32_t>();
        const auto indexed = advertised_services_.find(service_id);
        if (indexed == advertised_services_.end()) {
            return Error("Service ID is no longer advertised");
        }
        const auto entry = indexed->second;
        name = entry->first;
        advertised = &entry->second;
    } else {
        name = request.at("service").get<std::string>();
    }
    Json failure{{"op", "serviceCallFailure"}, {"service", name}};
    if (!services_.Allows(name)) {
        failure["message"] = "Service is not allowed";
        return failure;
    }
    if (!advertised) {
        auto entry = service_catalog_.find(name);
        if (entry == service_catalog_.end()) {
            RefreshServices();
            entry = service_catalog_.find(name);
        }
        if (entry == service_catalog_.end()) {
            failure["message"] = "Request or response schema is unavailable";
            return failure;
        }
        advertised = &entry->second;
    }
    if (!SameServiceSchemas(FindServiceSchemas(name), advertised->source)) {
        failure["message"] =
            "Service schema has changed; refresh the service catalog";
        return failure;
    }
    const auto encoding = request.value("encoding", "json");
    std::string bytes;
    bool valid = false;
    if (encoding == "json") {
        const auto json =
            is_binary ? std::move(binary) : request.at("value").dump();
        valid = advertised->request->EncodeJson(json, &bytes) &&
                bytes.size() <= kMaxPayloadBytes;
    } else if (encoding == "protobuf") {
        if (is_binary) {
            bytes = std::move(binary);
            valid = true;
        } else {
            valid = Base64Decode(
                request.at("data").get_ref<const std::string&>(), &bytes);
        }
        valid = valid && bytes.size() <= kMaxPayloadBytes &&
                advertised->request->Validate(bytes);
    }
    if (!valid) {
        failure["message"] = "Invalid service request";
        return failure;
    }
    auto native_request = std::make_shared<RawMessage>();
    native_request->message = std::move(bytes);
    bool timed_out = false;
    const auto response = Call<RawMessage, RawMessage>(
        node_, name, std::move(native_request), deadline, &timed_out, cancelled);
    if (cancelled && cancelled->load(std::memory_order_relaxed)) {
        return {};
    }
    if (!response || response->message.size() > kMaxPayloadBytes) {
        if (!response && (timed_out || Clock::now() >= deadline)) {
            failure["reason"] = "timedOut";
        }
        failure["message"] =
            "Service timed out or returned an oversized response";
        return failure;
    }
    std::string json;
    const bool response_valid =
        encoding == "json"
            ? advertised->response->DecodeJson(response->message, &json)
            : advertised->response->Validate(response->message);
    if (!response_valid) {
        failure["message"] = "Cannot decode service response";
        return failure;
    }
    if (json.size() > kMaxPayloadBytes) {
        failure["message"] = "Encoded service response is too large";
        return failure;
    }
    if (is_binary) {
        binary_reply->resize(13);
        auto* header = reinterpret_cast<uint8_t*>(binary_reply->data());
        header[0] = static_cast<uint8_t>(BinaryOpcode::SERVICE_CALL_RESPONSE);
        WriteUint32LE(header + 1, service_id);
        WriteUint32LE(header + 5, call_id);
        WriteUint32LE(header + 9, static_cast<uint32_t>(encoding.size()));
        binary_reply->append(encoding);
        binary_reply->append(encoding == "protobuf" ? response->message : json);
        return {{"service", name}};
    }
    Json output{{"op", "serviceCallResponse"},
                {"service", name},
                {"encoding", encoding}};
    if (encoding == "protobuf") {
        output["data"] = Base64Encode(response->message);
    } else {
        output["value"] = Json::parse(json);
    }
    return output;
}

Json AutolinkControl::FetchAsset(const Json& request,
                                 const std::atomic<bool>& cancelled,
                                 std::string* binary_reply) const {
    if (cancelled.load(std::memory_order_relaxed)) {
        return {};
    }
    const auto encoding = request.value("encoding", "base64");
    const auto request_id = BinaryAssetRequestId(request);
    if (encoding == "binary") {
        if (!request_id) {
            return Error("Invalid asset request identifier");
        }
    } else if (encoding != "base64") {
        return Error("Invalid asset response encoding");
    }
    std::string bytes =
        request_id ? AssetResponse(*request_id, {}, {}) : std::string{};
    const auto uri_field = request.find("uri");
    const bool valid_uri = uri_field != request.end() && uri_field->is_string();
    const std::string empty_uri;
    const auto& uri =
        valid_uri ? uri_field->get_ref<const std::string&>() : empty_uri;
    const auto offset = request.find("offset");
    const auto length = request.find("length");
    const auto precondition = request.find("ifVersion");
    std::string_view if_version;
    if (precondition != request.end() && precondition->is_string()) {
        if_version = precondition->get_ref<const std::string&>();
    }
    const bool ranged = offset != request.end() || length != request.end();
    std::optional<AssetRange> range;
    if (offset != request.end() && offset->is_number_unsigned() &&
        length != request.end() && length->is_number_unsigned()) {
        const auto start = offset->get<uint64_t>();
        const auto count = length->get<uint64_t>();
        if (start <= kMaxAssetOffset && count > 0 && count <= kMaxAssetBytes) {
            range = AssetRange{start, static_cast<size_t>(count)};
        }
    }
    std::string error;
    std::string version;
    uint64_t total_size = 0;
    if (root_.Get() < 0) {
        error = "Asset access is disabled";
    } else if (!valid_uri) {
        error = "Expected an asset URI string";
    } else if (ranged && !range) {
        error = "Invalid asset byte range";
    } else if (precondition != request.end() &&
               (if_version.empty() || if_version.size() > 256)) {
        error = "Invalid asset version";
    } else if (uri.size() > kMaxAssetUriBytes ||
               uri.find('\0') != std::string::npos ||
               (assets_.Enabled() && !assets_.Allows(uri))) {
        error = kAssetUnavailable;
    } else if (const auto* failure =
                   ReadAsset(root_.Get(), uri, range, if_version, cancelled,
                             &total_size, &version, &bytes)) {
        error = failure;
    }
    if (cancelled.load(std::memory_order_relaxed)) {
        return {};
    }
    if (request_id) {
        *binary_reply = error.empty() ? std::move(bytes)
                                     : AssetResponse(*request_id, {}, error);
        return {};
    }
    const bool ok = error.empty();
    Json response{{"op", "fetchAssetResponse"},
                  {"uri", uri},
                  {"ok", ok},
                  {"data", ok ? Base64Encode(bytes) : ""},
                  {"message", error}};
    if (ok) {
        response["version"] = std::move(version);
        if (range) {
            response["offset"] = range->offset;
            response["totalSize"] = total_size;
        }
    }
    return response;
}

std::shared_ptr<proto::Params> AutolinkControl::ReadParameters(
    const std::string& node, Clock::time_point deadline,
    const std::atomic<bool>* cancelled) {
    auto request = std::make_shared<proto::NodeName>();
    request->set_value(node);
    return Call<proto::NodeName, proto::Params>(
        node_, FixParameterServiceName(node, LIST_PARAMETERS_SERVICE_NAME),
        std::move(request), deadline, nullptr, cancelled);
}

std::shared_ptr<proto::Param> AutolinkControl::ReadParameter(
    const std::string& node, const std::string& name,
    Clock::time_point deadline, const std::atomic<bool>* cancelled) {
    const auto service =
        FixParameterServiceName(node, GET_PARAMETER_SERVICE_NAME);
    if (!service_discovery::TopologyManager::Instance()
             ->service_manager()
             ->HasService(service)) {
        return nullptr;
    }
    auto request = std::make_shared<proto::ParamName>();
    request->set_value(name.substr(node.size() + 1));
    auto value = Call<proto::ParamName, proto::Param>(
        node_, service, request, deadline, nullptr, cancelled);
    if (value && (value->name().empty() || value->name() == request->value())) {
        return value;
    }
    return nullptr;
}

bool AutolinkControl::VisitParameters(
    const std::set<std::string>& names, Clock::time_point deadline,
    const std::atomic<bool>* cancelled,
    const std::function<bool(const std::string&, const proto::Param&)>& visit) {
    deadline = std::min(deadline, Clock::now() + kParameterBatchBudget);
    const auto should_stop = [&] {
        return (cancelled && cancelled->load(std::memory_order_relaxed)) ||
               Clock::now() >= deadline;
    };
    if (should_stop()) {
        return false;
    }
    const auto nodes = FindParameterNodes();
    if (names.size() == 1) {
        const auto& name = *names.begin();
        const auto node = ParameterNode(nodes, name);
        if (node.empty() || !parameters_.Allows(name)) {
            return true;
        }
        if (const auto value = ReadParameter(node, name, deadline, cancelled)) {
            return !should_stop() &&
                   (value->name().empty() || visit(name, *value));
        }
        // Fall back for list-only nodes or if the single read did not complete.
    }
    ParameterNodes requested_nodes;
    for (const auto& name : names) {
        if (parameters_.Allows(name)) {
            auto node = ParameterNode(nodes, name);
            if (!node.empty()) {
                requested_nodes.insert(std::move(node));
            }
        }
    }
    const auto& nodes_to_read = names.empty() ? nodes : requested_nodes;
    bool complete = true;
    for (const auto& node : nodes_to_read) {
        if (should_stop()) {
            return false;
        }
        const auto result = ReadParameters(node, deadline, cancelled);
        if (!result) {
            complete = false;
            continue;
        }
        for (const auto& value : result->param()) {
            if (should_stop()) {
                return false;
            }
            const auto name = node + "/" + value.name();
            if (parameters_.Allows(name) &&
                (names.empty() || names.count(name)) && !visit(name, value)) {
                return false;
            }
        }
    }
    return complete;
}

Json AutolinkControl::GetParameters(const Json& request,
                                    Clock::time_point deadline,
                                    const std::atomic<bool>* cancelled) {
    if (!readable_ || !parameters_.Enabled()) {
        return Error("Parameter access is disabled");
    }
    const auto names = request.value("parameterNames", std::set<std::string>{});
    if (names.size() > 64) {
        return Error("Too many parameters in one request");
    }
    auto values = Json::array();
    size_t remaining = kParameterResponseBudget;
    bool partial = false;
    const bool complete = VisitParameters(
        names, deadline, cancelled, [&](const auto& name, const auto& value) {
            if (name.size() > kMaxParameterNameBytes) {
                partial = true;
                return true;
            }
            auto encoded = EncodeParameter(name, value);
            const auto bytes = encoded.bytes + 1;
            if (bytes > remaining) {
                return false;
            }
            remaining -= bytes;
            partial = partial || encoded.item.contains("error");
            values.push_back(std::move(encoded.item));
            return true;
        });
    return {{"op", "parameterValues"},
            {"parameters", std::move(values)},
            {"partial", partial || !complete}};
}

Json AutolinkControl::SetParameters(const Json& request,
                                    Clock::time_point deadline,
                                    std::vector<ControlReply>* notices) {
    if (!writable_ || !parameters_.Enabled()) {
        return Error("Parameter writes are disabled");
    }
    const auto& entries = request.at("parameters");
    if (!entries.is_array() || entries.size() > 16) {
        return Error("Expected up to 16 parameter values");
    }
    for (const auto& item : entries) {
        if (!item.is_object() || !item.contains("name") ||
            !item["name"].is_string() ||
            (item.contains("type") && !item["type"].is_string()) ||
            (item.contains("value") && !item["value"].is_null() &&
             item.value("type", "") == "protobuf" &&
             (!item.contains("schemaName") ||
              !item["schemaName"].is_string()))) {
            return Error("Invalid parameter value");
        }
    }
    deadline = std::min(deadline, Clock::now() + kParameterBatchBudget);
    const auto nodes = FindParameterNodes();
    auto results = Json::array();
    for (const auto& item : entries) {
        const auto name = item.at("name").get<std::string>();
        auto node = ParameterNode(nodes, name);
        bool ok = false;
        if (Clock::now() < deadline && parameters_.Allows(name) &&
            !node.empty()) {
            const auto local_name = name.substr(node.size() + 1);
            std::shared_ptr<proto::BoolResult> response;
            std::shared_ptr<proto::Param> value;
            if (!item.contains("value") || item["value"].is_null()) {
                auto remove = std::make_shared<proto::ParamName>();
                remove->set_value(local_name);
                response = Call<proto::ParamName, proto::BoolResult>(
                    node_,
                    FixParameterServiceName(node, UNSET_PARAMETER_SERVICE_NAME),
                    std::move(remove), deadline);
            } else {
                value = std::make_shared<proto::Param>();
                value->set_name(local_name);
                if (AssignParameter(item, value.get())) {
                    response = Call<proto::Param, proto::BoolResult>(
                        node_,
                        FixParameterServiceName(node,
                                                SET_PARAMETER_SERVICE_NAME),
                        value, deadline);
                }
            }
            ok = response && response->value();
            if (ok) {
                NotifyParameterWrite(name, value.get(), notices);
            }
        }
        results.push_back({{"name", name}, {"ok", ok}});
    }
    return {{"op", "setParametersResult"}, {"results", results}};
}

void AutolinkControl::NotifyParameterWrite(
    const std::string& name, const proto::Param* value,
    std::vector<ControlReply>* notices) {
    std::shared_ptr<const Json> updated;
    std::shared_ptr<const std::string> payload;
    for (auto& [id, client] : clients_) {
        const auto watch = client.watched.find(name);
        if (watch == client.watched.end()) {
            continue;
        }
        if (!updated) {
            auto item = value ? EncodeParameter(name, *value).item
                              : Json{{"name", name}, {"value", nullptr}};
            updated = std::make_shared<const Json>(std::move(item));
        }
        if (watch->second && *watch->second == *updated) {
            continue;
        }
        if (!payload) {
            payload = ParameterUpdatePayload(Json::array({*updated}));
        }
        notices->push_back({id, payload});
        watch->second = updated;
    }
}

Json AutolinkControl::WatchParameters(ClientState& client, const Json& request,
                                      bool subscribe,
                                      Clock::time_point deadline,
                                      const std::atomic<bool>* cancelled) {
    if (!subscribable_ || !parameters_.Enabled()) {
        return Error("Parameter subscriptions are disabled");
    }
    const auto field = request.find("parameterNames");
    if (field == request.end() || !field->is_array() ||
        !std::all_of(field->begin(), field->end(),
                     [](const Json& name) { return name.is_string(); })) {
        return Error("Expected an array of parameter names");
    }
    const auto names = field->get<std::set<std::string>>();
    if (names.size() > kMaxParameterWatches) {
        return Error("Too many parameter names");
    }

    std::set<std::string> accepted;
    bool complete = true;
    if (subscribe) {
        const auto add = [&](const std::string& name) {
            if (client.watched.size() >= kMaxParameterWatches &&
                !client.watched.count(name)) {
                return false;
            }
            client.watched.try_emplace(name);
            accepted.insert(name);
            return true;
        };
        if (names.empty()) {
            complete = VisitParameters(
                {}, deadline, cancelled,
                [&](const auto& name, const auto&) {
                    if (name.size() > kMaxParameterNameBytes) {
                        complete = false;
                        return true;
                    }
                    return add(name);
                }) && complete;
        } else {
            for (const auto& name : names) {
                if (name.size() > kMaxParameterNameBytes ||
                    !parameters_.Allows(name) || !add(name)) {
                    complete = false;
                }
            }
        }
    } else if (names.empty()) {
        for (const auto& [name, _] : client.watched) {
            accepted.insert(name);
        }
        client.watched.clear();
    } else {
        for (const auto& name : names) {
            if (client.watched.erase(name)) {
                accepted.insert(name);
            }
        }
    }
    return {{"op", "parameterSubscriptions"},
            {"parameterNames", std::move(accepted)},
            {"partial", !complete}};
}

Json AutolinkControl::Handle(ClientId id, const Json& request,
                             std::string binary, Clock::time_point deadline,
                             const std::atomic<bool>* cancelled,
                             std::string* binary_reply,
                             std::vector<ControlReply>* notices) {
    auto& client = clients_[id];
    const auto& op = request.at("op").get_ref<const std::string&>();
    if (op == "advertise" || op == "unadvertise") {
        return ChangePublications(client, request, op == "advertise");
    }
    if (op == "publish") {
        return Publish(client, request, std::move(binary), cancelled);
    }
    if (op == "listServices") {
        return ListServices(request);
    }
    if (op == "callService") {
        return CallService(request, std::move(binary), deadline, cancelled,
                           binary_reply);
    }
    if (op == "getParameters") {
        return GetParameters(request, deadline, cancelled);
    }
    if (op == "setParameters") {
        return SetParameters(request, deadline, notices);
    }
    if (op == "subscribeParameterUpdates" ||
        op == "unsubscribeParameterUpdates") {
        return WatchParameters(client, request,
                               op == "subscribeParameterUpdates", deadline,
                               cancelled);
    }
    return Error("Unsupported operation");
}

void AutolinkControl::PruneClients(
    const std::unordered_set<ClientId>& connected) {
    for (auto client = clients_.begin(); client != clients_.end();) {
        if (!connected.count(client->first)) {
            client = clients_.erase(client);
        } else {
            ++client;
        }
    }
}

std::vector<ControlReply> AutolinkControl::Poll(
    const std::unordered_set<ClientId>& connected) {
    std::vector<ControlReply> notices;
    if (services_.Enabled() && !connected.empty()) {
        RefreshServices();
        struct ServiceNotices {
            std::shared_ptr<const std::string> removed;
            std::shared_ptr<const std::string> added;
            std::vector<uint32_t> removed_ids;
            std::vector<uint32_t> added_ids;
            bool removals_incomplete = false;
        };
        std::map<std::set<uint32_t>, std::shared_ptr<ServiceNotices>>
            payloads_by_catalog;
        for (const auto id : connected) {
            auto& client = clients_[id];
            if (client.service_catalog_revision == service_catalog_revision_) {
                continue;
            }
            auto& announced = client.announced_services;
            const auto [entry, first] =
                payloads_by_catalog.try_emplace(announced);
            auto& cached = entry->second;
            if (first) {
                cached = std::make_shared<ServiceNotices>();
                auto& payloads = *cached;
                for (const auto old : announced) {
                    if (!advertised_services_.count(old)) {
                        if (payloads.removed_ids.size() ==
                            kServiceRemovalPageLimit) {
                            payloads.removals_incomplete = true;
                            break;
                        }
                        payloads.removed_ids.push_back(old);
                    }
                }
                if (!payloads.removed_ids.empty()) {
                    payloads.removed = std::make_shared<const std::string>(Json{
                        {"op", "unadvertiseServices"},
                        {"serviceIds", payloads.removed_ids}}.dump());
                }
                auto added = Json::array();
                size_t bytes = 0;
                for (const auto& [service_id, entry] : advertised_services_) {
                    if (payloads.removals_incomplete) {
                        break;
                    }
                    if (announced.count(service_id)) {
                        continue;
                    }
                    const auto& service = entry->second;
                    if (!added.empty() &&
                        bytes + service.description_bytes + 1 >
                            kServicePageTarget) {
                        break;
                    }
                    added.push_back(service.description);
                    payloads.added_ids.push_back(service_id);
                    bytes += service.description_bytes + 1;
                }
                if (!added.empty()) {
                    payloads.added = std::make_shared<const std::string>(Json{
                        {"op", "advertiseServices"},
                        {"services", std::move(added)}}.dump());
                }
            }
            if (!cached->removed && !cached->added) {
                client.service_catalog_revision = service_catalog_revision_;
                continue;
            }
            notices.push_back({
                id, cached->removed ? cached->removed : cached->added,
                [this, id, payloads = cached] {
                    const auto it = clients_.find(id);
                    if (it == clients_.end()) {
                        return;
                    }
                    auto& state = it->second;
                    for (const auto removed : payloads->removed_ids) {
                        state.announced_services.erase(removed);
                    }
                    state.announced_services.insert(payloads->added_ids.begin(),
                                                    payloads->added_ids.end());
                    if (!payloads->removals_incomplete &&
                        state.announced_services.size() ==
                            advertised_services_.size()) {
                        state.service_catalog_revision = service_catalog_revision_;
                    }
                },
                cached->removed ? cached->added : nullptr,
                PollNoticeKind::ServiceCatalog});
        }
    }
    if (std::none_of(clients_.begin(), clients_.end(), [&](const auto& client) {
            return connected.count(client.first) && !client.second.watched.empty();
        })) {
        return notices;
    }
    const auto nodes = FindParameterNodes();
    struct WatchedParameter {
        std::string node;
        std::shared_ptr<const Json> value;
    };
    std::map<std::string, WatchedParameter> watched;
    // An empty value indicates that the node has multiple distinct watches.
    std::map<std::string, std::string> watched_nodes;
    for (const auto& [id, client] : clients_) {
        if (!connected.count(id)) {
            continue;
        }
        for (const auto& watch : client.watched) {
            const auto& name = watch.first;
            auto [entry, added] = watched.try_emplace(name);
            if (added) {
                entry->second.node = ParameterNode(nodes, name);
                if (!entry->second.node.empty()) {
                    const auto [target, first] =
                        watched_nodes.try_emplace(entry->second.node, name);
                    if (!first) {
                        target->second.clear();
                    }
                }
            }
        }
    }
    struct ParameterBatch {
        std::shared_ptr<proto::Param> single;
        std::shared_ptr<proto::Params> list;
    };
    std::vector<ParameterBatch> batches;
    std::set<std::string> refreshed;
    std::map<std::string, const proto::Param*> latest;
    auto next = watched_nodes.upper_bound(last_watch_node_);
    const auto budget_end = Clock::now() + kParameterPollBudget;
    const auto max_nodes =
        std::min(watched_nodes.size(), kParameterPollNodesPerRound);
    for (size_t i = 0; i < max_nodes && Clock::now() < budget_end; ++i, ++next) {
        if (next == watched_nodes.end()) {
            next = watched_nodes.begin();
        }
        const auto& target = next->first;
        last_watch_node_ = target;
        const auto deadline =
            max_nodes > 1
                ? std::min(budget_end, Clock::now() + kParameterPollNodeBudget)
                : budget_end;
        auto& batch = batches.emplace_back();
        if (!next->second.empty()) {
            batch.single = ReadParameter(target, next->second, deadline);
        }
        if (batch.single) {
            refreshed.insert(target);
            if (!batch.single->name().empty()) {
                latest.emplace(next->second, batch.single.get());
            }
        } else if ((batch.list = ReadParameters(target, deadline))) {
            refreshed.insert(target);
            for (const auto& param : batch.list->param()) {
                auto name = target + "/" + param.name();
                if (watched.count(name)) {
                    latest.emplace(std::move(name), &param);
                }
            }
        }
    }
    for (auto& [id, client] : clients_) {
        if (!connected.count(id)) {
            continue;
        }
        auto updates = Json::array();
        std::vector<std::pair<std::string, std::shared_ptr<const Json>>> accepted;
        for (auto& [name, previous] : client.watched) {
            auto& current = watched.at(name);
            if (!current.node.empty() && !refreshed.count(current.node)) {
                continue;
            }
            if (!current.value) {
                const auto found = latest.find(name);
                auto value = found == latest.end()
                                 ? Json{{"name", name}, {"value", nullptr}}
                                 : EncodeParameter(name, *found->second).item;
                current.value =
                    previous && *previous == value
                        ? previous
                        : std::make_shared<const Json>(std::move(value));
            }
            if (current.value != previous &&
                (!previous || *current.value != *previous)) {
                updates.push_back(*current.value);
                accepted.emplace_back(name, current.value);
            }
        }
        if (!updates.empty()) {
            notices.push_back({
                id, ParameterUpdatePayload(std::move(updates)),
                [this, id, accepted = std::move(accepted)]() mutable {
                    const auto client = clients_.find(id);
                    if (client == clients_.end()) {
                        return;
                    }
                    for (auto& [name, value] : accepted) {
                        const auto watch = client->second.watched.find(name);
                        if (watch != client->second.watched.end()) {
                            watch->second = std::move(value);
                        }
                    }
                }});
        }
    }
    return notices;
}

}  // namespace

std::unique_ptr<ControlBackend> CreateAutolinkControl(
    const BridgeOptions& options, const std::shared_ptr<Node>& node) {
    if (!options.asset_uri_allowlist.empty() && options.asset_root.empty()) {
        throw std::invalid_argument(
            "The asset URI allowlist requires an asset root");
    }
    if (options.descriptor_set.empty() &&
        options.client_topic_whitelist.empty() &&
        options.call_service_whitelist.empty() &&
        options.parameter_whitelist.empty() && options.asset_root.empty()) {
        return nullptr;
    }
    return std::make_unique<AutolinkControl>(options, node);
}

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
