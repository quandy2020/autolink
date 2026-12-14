/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/bridge/autolink_control.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <deque>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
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
#include "autolink/transport/qos/qos_profile_conf.hpp"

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
constexpr size_t kParameterUpdatePageTarget = 1024 * 1024;
constexpr size_t kMaxPublications = 16;
constexpr auto kParameterBatchBudget = 2s;
constexpr auto kParameterPollBudget = 1100ms;
constexpr auto kParameterPollNodeBudget = 350ms;
constexpr size_t kParameterPollNodesPerRound = 4;
constexpr size_t kMaxParameterEvents = 128;
constexpr size_t kControlInboxBytes = 4 * 1024 * 1024;
constexpr char kPublicationSchemaConflict[] =
    "Publication schema conflicts with channel endpoints";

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
                      const std::atomic<bool>& cancelled,
                      const std::function<bool(size_t)>& can_read,
                      uint64_t* total_size,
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
    const auto max_size = range || !output ? kMaxAssetOffset : kMaxAssetBytes;
    if (start > size || size > max_size) {
        return kAssetUnavailable;
    }
    *total_size = size;
    if (!output) {
        return nullptr;
    }
    const auto count = static_cast<size_t>(
        range ? std::min<uint64_t>(range->length, size - start) : size);
    if (!can_read(count)) {
        return kAssetBackpressure;
    }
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
    std::set<uint64_t> providers;
};

bool SameServiceSchemas(const ServiceSchemas& a, const ServiceSchemas& b) {
    return a.request.type == b.request.type &&
           a.request.desc == b.request.desc &&
           a.response.type == b.response.type &&
           a.response.desc == b.response.desc;
}

bool SameService(const ServiceSchemas& a, const ServiceSchemas& b) {
    return a.providers == b.providers && SameServiceSchemas(a, b);
}

ServiceSchemas FindServiceSchemas(const std::string& name) {
    auto topology = service_discovery::TopologyManager::Instance();
    std::vector<RoleAttributes> readers, writers;
    topology->channel_manager()->GetReadersOfChannel(
        name + SRV_CHANNEL_REQ_SUFFIX, &readers);
    topology->channel_manager()->GetWritersOfChannel(
        name + SRV_CHANNEL_RES_SUFFIX, &writers);
    ServiceSchemas result{FindSchema(readers), FindSchema(writers), {}};
    for (const auto& writer : writers) {
        if (!result.response.type.empty() &&
            writer.message_type() == result.response.type) {
            result.providers.insert(writer.id());
        }
    }
    return result;
}

template <typename Request, typename Response>
std::shared_ptr<Response> Call(
    const std::shared_ptr<Node>& node, const std::string& service,
    std::shared_ptr<Request> request,
    Clock::time_point deadline = Clock::time_point::max(),
    bool* timed_out = nullptr, const std::atomic<bool>* cancelled = nullptr,
    const std::function<bool()>& can_dispatch = {}) {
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
    if (can_dispatch && !can_dispatch()) {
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
        if (publish_.Enabled()) {
            const std::weak_ptr<std::atomic<uint64_t>> revision =
                publication_topology_revision_;
            publication_topology_listener_ =
                service_discovery::TopologyManager::Instance()
                    ->channel_manager()
                    ->AddChangeListener([revision](const proto::ChangeMsg& change) {
                        const auto& role = change.role_attr();
                        if (role.message_type().empty() ||
                            role.message_type() == kRawType ||
                            EndsWith(role.channel_name(), SRV_CHANNEL_REQ_SUFFIX) ||
                            EndsWith(role.channel_name(), SRV_CHANNEL_RES_SUFFIX) ||
                            EndsWith(role.channel_name(), PARAMETER_EVENT_CHANNEL_SUFFIX)) {
                            return;
                        }
                        if (const auto active = revision.lock()) {
                            active->fetch_add(1, std::memory_order_release);
                        }
                    });
        }
        if (services_.Enabled()) {
            const std::weak_ptr<ControlInbox> inbox = control_events_;
            const auto notify = [inbox] {
                if (const auto events = inbox.lock()) {
                    events->service_topology_revision.fetch_add(
                        1, std::memory_order_release);
                    std::lock_guard<std::mutex> lock(events->mutex);
                    if (!events->services_changed) {
                        events->services_changed = true;
                        if (events->wakeup) {
                            events->wakeup();
                        }
                    }
                }
            };
            auto* topology = service_discovery::TopologyManager::Instance();
            service_topology_listener_ =
                topology->service_manager()->AddChangeListener(
                    [notify, allowed = services_](const proto::ChangeMsg& change) {
                        if (change.role_type() == proto::ROLE_SERVER &&
                            allowed.Allows(change.role_attr().service_name())) {
                            notify();
                        }
                    });
            service_channel_listener_ =
                topology->channel_manager()->AddChangeListener(
                    [notify, allowed = services_](const proto::ChangeMsg& change) {
                        const auto& channel = change.role_attr().channel_name();
                        if (change.role_type() != proto::ROLE_READER &&
                            change.role_type() != proto::ROLE_WRITER) {
                            return;
                        }
                        const std::string_view suffix =
                            change.role_type() == proto::ROLE_READER
                                ? SRV_CHANNEL_REQ_SUFFIX : SRV_CHANNEL_RES_SUFFIX;
                        if (!EndsWith(channel, suffix)) {
                            return;
                        }
                        const auto name =
                            channel.substr(0, channel.size() - suffix.size());
                        if (allowed.Allows(name) ||
                            (!name.empty() && name.front() == '/' &&
                             allowed.Allows(name.substr(1)))) {
                            notify();
                        }
                    });
        }
    }

    ~AutolinkControl() override;
    Json Handle(ClientId client, const Json& request, std::string binary,
                Clock::time_point deadline, const std::atomic<bool>* cancelled,
                std::string* binary_reply,
                std::vector<ControlReply>* notices) override;
    Json FetchAsset(const Json& request,
                    const std::atomic<bool>& cancelled,
                    const std::function<bool(size_t)>& can_read,
                    std::string* binary_reply) const override;
    void PruneClients(const std::unordered_set<ClientId>& connected) override;
    void SetEventWakeup(std::function<void()> wakeup) override;
    std::vector<ControlReply> DrainEvents() override;
    uint64_t DroppedParameterEvents() const override {
        return control_events_->dropped.load(std::memory_order_relaxed);
    }
    uint64_t ServiceTopologyRefreshes() const override {
        return service_topology_refreshes_.load(std::memory_order_relaxed);
    }
    std::vector<ControlReply> PollServiceCatalog(
        const std::unordered_set<ClientId>& connected) override;
    std::vector<ControlReply> Poll(
        const std::unordered_set<ClientId>& connected) override;

private:
    struct Publication {
        std::string encoding;
        std::string type;
        std::shared_ptr<const ProtobufSchema> codec;
        std::shared_ptr<Writer<RawMessage>> writer;
        uint64_t checked_revision = 0;
        bool compatible = false;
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
    using ParameterValue = std::shared_ptr<const Json>;
    using StagedParameterValues =
        std::unordered_map<const ParameterValue*, ParameterValue>;

    struct ClientState {
        std::set<uint32_t> announced_services;
        uint64_t service_catalog_revision = 0;
        std::map<uint32_t, Publication> publications;
        std::map<std::string, ParameterValue> watched;
    };

    struct ParameterEventSource {
        std::string node;
        uint64_t writer_id;
    };

    struct ParameterEventRecord {
        std::shared_ptr<const ParameterEventSource> source;
        std::shared_ptr<const proto::ParameterEvent> event;
        size_t bytes;
    };

    struct ParameterBatch {
        std::string node;
        std::string name;
        std::shared_ptr<proto::Param> single;
        std::shared_ptr<proto::Params> list;
    };

    struct ParameterPollResult {
        uint64_t start_change = 0;
        std::vector<ParameterBatch> batches;
    };

    struct ControlInbox {
        std::mutex mutex;
        std::function<void()> wakeup;
        bool services_changed = false;
        std::atomic<uint64_t> service_topology_revision{0};
        std::map<std::string, std::set<std::string>> watched;
        std::deque<ParameterEventRecord> pending;
        std::optional<ParameterPollResult> poll_result;
        size_t bytes = 0;
        std::atomic<uint64_t> dropped{0};
    };

    Json ChangePublications(ClientState& client, const Json& request,
                            bool advertise);
    const char* AddPublication(ClientState& client, uint32_t id,
                               const Json& request);
    const char* CheckPublicationTopology(Publication& publication) const;
    Json Publish(ClientState& client, const Json& request, std::string binary,
                 const std::atomic<bool>* cancelled);
    void RefreshServices();
    void AppendServiceNotices(std::vector<ControlReply>* notices);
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
                              std::vector<ControlReply>* notices,
                              StagedParameterValues& staged);
    void RefreshParameterEventReaders(const ParameterNodes& nodes);
    void DrainParameterEvents(std::vector<ControlReply>* notices);
    void StartParameterPoll();
    void ApplyParameterPoll(const ParameterPollResult& result,
                            std::vector<ControlReply>* notices);
    bool ObserveParameterVersion(const std::string& name, const std::string& node,
                                 const proto::ParameterVersion& version,
                                 bool is_event);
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
    std::shared_ptr<std::atomic<uint64_t>> publication_topology_revision_ =
        std::make_shared<std::atomic<uint64_t>>(1);
    service_discovery::Manager::ChangeConnection publication_topology_listener_;
    std::shared_ptr<ControlInbox> control_events_ =
        std::make_shared<ControlInbox>();
    service_discovery::Manager::ChangeConnection service_topology_listener_;
    service_discovery::Manager::ChangeConnection service_channel_listener_;
    std::atomic<uint64_t> service_topology_refreshes_{0};
    std::map<std::string, std::shared_ptr<const ParameterEventSource>>
        event_readers_;
    std::map<std::string, std::string> parameter_watch_nodes_;
    std::map<std::string, proto::ParameterVersion> parameter_versions_;
    std::map<std::string, uint64_t> legacy_parameter_changes_;
    uint64_t parameter_change_sequence_ = 0;
    std::mutex service_catalog_mutex_;
    ServiceCatalog service_catalog_;
    // Only entries with a wire description are addressable by service ID.
    std::map<uint32_t, ServiceCatalog::const_iterator> advertised_services_;
    uint64_t service_catalog_revision_ = 1;
    Clock::time_point next_service_list_refresh_{};
    uint32_t next_service_id_ = 1;
    std::string last_watch_node_;
    std::atomic<bool> parameter_poll_cancelled_{false};
    std::future<void> parameter_poll_worker_;
};

AutolinkControl::~AutolinkControl() {
    publication_topology_listener_.Disconnect();
    service_topology_listener_.Disconnect();
    service_channel_listener_.Disconnect();
    parameter_poll_cancelled_.store(true, std::memory_order_relaxed);
    SetEventWakeup({});
    if (parameter_poll_worker_.valid()) {
        parameter_poll_worker_.wait();
    }
    for (const auto& [node, _] : event_readers_) {
        node_->DeleteReader(
            common::GlobalData::CanonicalChannelName(ParameterEventChannel(node)));
    }
}

void AutolinkControl::SetEventWakeup(std::function<void()> wakeup) {
    std::lock_guard<std::mutex> lock(control_events_->mutex);
    control_events_->wakeup = std::move(wakeup);
}

void AutolinkControl::RefreshParameterEventReaders(const ParameterNodes& nodes) {
    const auto manager =
        service_discovery::TopologyManager::Instance()->channel_manager();
    ParameterNodes wanted;
    std::map<std::string, std::set<std::string>> watched;
    parameter_watch_nodes_.clear();
    for (const auto& [_, client] : clients_) {
        for (const auto& watch : client.watched) {
            const auto& name = watch.first;
            const auto [route, added] = parameter_watch_nodes_.try_emplace(name);
            if (added) {
                route->second = ParameterNode(nodes, name);
                if (!route->second.empty()) {
                    wanted.insert(route->second);
                    watched[route->second].insert(
                        name.substr(route->second.size() + 1));
                }
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(control_events_->mutex);
        control_events_->watched.swap(watched);
    }
    for (auto version = parameter_versions_.begin();
         version != parameter_versions_.end();) {
        if (parameter_watch_nodes_.count(version->first)) {
            ++version;
        } else {
            version = parameter_versions_.erase(version);
        }
    }
    for (auto change = legacy_parameter_changes_.begin();
         change != legacy_parameter_changes_.end();) {
        if (parameter_watch_nodes_.count(change->first)) {
            ++change;
        } else {
            change = legacy_parameter_changes_.erase(change);
        }
    }
    for (auto entry = event_readers_.begin(); entry != event_readers_.end();) {
        if (wanted.count(entry->first)) {
            ++entry;
        } else {
            node_->DeleteReader(common::GlobalData::CanonicalChannelName(
                ParameterEventChannel(entry->first)));
            entry = event_readers_.erase(entry);
        }
    }
    const auto& event_type = proto::ParameterEvent::descriptor()->full_name();
    for (const auto& node : wanted) {
        const auto channel = common::GlobalData::CanonicalChannelName(
            ParameterEventChannel(node));
        std::vector<RoleAttributes> writers;
        manager->GetWritersOfChannel(channel, &writers);
        const auto writer =
            std::find_if(writers.begin(), writers.end(), [&](const auto& writer) {
                return writer.node_name() == node &&
                       writer.message_type() == event_type;
            });
        if (writer == writers.end()) {
            if (event_readers_.erase(node)) {
                node_->DeleteReader(channel);
            }
            continue;
        }
        if (const auto existing = event_readers_.find(node);
            existing != event_readers_.end()) {
            if (existing->second->writer_id == writer->id()) {
                continue;
            }
            event_readers_.erase(existing);
            node_->DeleteReader(channel);
        }
        ReaderConfig config;
        config.channel_name = channel;
        config.qos_profile = transport::QosProfileConf::QOS_PROFILE_PARAM_EVENT;
        config.qos_profile.set_depth(PARAMETER_EVENT_QUEUE_DEPTH);
        config.pending_queue_size = PARAMETER_EVENT_QUEUE_DEPTH;
        config.read_fifo = true;
        const auto source = std::make_shared<const ParameterEventSource>(
            ParameterEventSource{node, writer->id()});
        const std::weak_ptr<ControlInbox> inbox = control_events_;
        if (node_->CreateReader<proto::ParameterEvent>(
                config, [inbox, source](const auto& event) {
                    auto shared = inbox.lock();
                    if (!shared || !event) {
                        return;
                    }
                    if (!event->has_updated() && !event->has_removed()) {
                        return;
                    }
                    if (event->version().writer_id() &&
                        event->version().writer_id() != source->writer_id) {
                        return;
                    }
                    const auto& name = event->has_updated()
                                           ? event->updated().name()
                                           : event->removed().value();
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    const auto watched = shared->watched.find(source->node);
                    if (watched == shared->watched.end() ||
                        !watched->second.count(name)) {
                        return;
                    }
                    const auto bytes = event->ByteSizeLong();
                    if (bytes > MAX_PARAMETER_EVENT_BYTES) {
                        shared->dropped.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                    const bool needs_wakeup = shared->pending.empty();
                    while (shared->pending.size() >= kMaxParameterEvents ||
                           shared->bytes + bytes > kControlInboxBytes) {
                        shared->bytes -= shared->pending.front().bytes;
                        shared->pending.pop_front();
                        shared->dropped.fetch_add(1, std::memory_order_relaxed);
                    }
                    shared->pending.push_back({source, event, bytes});
                    shared->bytes += bytes;
                    if (needs_wakeup && shared->wakeup) {
                        shared->wakeup();
                    }
                })) {
            event_readers_.emplace(node, source);
        }
    }
}

bool AutolinkControl::ObserveParameterVersion(
    const std::string& name, const std::string& node,
    const proto::ParameterVersion& version, bool is_event) {
    if (!version.writer_id()) {
        return true;
    }
    const auto reader = event_readers_.find(node);
    if (reader != event_readers_.end() &&
        version.writer_id() != reader->second->writer_id) {
        return false;
    }
    auto& previous = parameter_versions_[name];
    // A snapshot may be retried at the same revision after backpressure.
    if (previous.writer_id() == version.writer_id() &&
        (version.revision() < previous.revision() ||
         (is_event && version.revision() == previous.revision()))) {
        return false;
    }
    previous = version;
    return true;
}

void AutolinkControl::DrainParameterEvents(std::vector<ControlReply>* notices) {
    std::deque<ParameterEventRecord> pending;
    {
        std::lock_guard<std::mutex> lock(control_events_->mutex);
        pending.swap(control_events_->pending);
        control_events_->bytes = 0;
    }
    StagedParameterValues staged;
    for (const auto& record : pending) {
        const auto& source = record.source;
        const auto& event = record.event;
        const auto reader = event_readers_.find(source->node);
        if (reader == event_readers_.end() || reader->second != source ||
            (!event->has_updated() && !event->has_removed())) {
            continue;
        }
        const auto& local_name = event->has_updated() ? event->updated().name()
                                                       : event->removed().value();
        if (local_name.empty() ||
            source->node.size() + 1 + local_name.size() > kMaxParameterNameBytes) {
            continue;
        }
        auto name = source->node + "/" + local_name;
        const auto route = parameter_watch_nodes_.find(name);
        if (route == parameter_watch_nodes_.end() ||
            route->second != source->node ||
            !ObserveParameterVersion(name, source->node, event->version(), true)) {
            continue;
        }
        NotifyParameterWrite(
            name, event->has_updated() ? &event->updated() : nullptr, notices,
            staged);
        if (!event->version().writer_id()) {
            legacy_parameter_changes_[name] = ++parameter_change_sequence_;
        }
    }
}

std::vector<ControlReply> AutolinkControl::DrainEvents() {
    std::vector<ControlReply> notices;
    std::optional<ParameterPollResult> result;
    bool services_changed;
    {
        std::lock_guard<std::mutex> lock(control_events_->mutex);
        result.swap(control_events_->poll_result);
        services_changed = std::exchange(control_events_->services_changed, false);
    }
    if (services_changed) {
        std::lock_guard<std::mutex> lock(service_catalog_mutex_);
        next_service_list_refresh_ = {};
        if (!clients_.empty()) {
            RefreshServices();
            service_topology_refreshes_.fetch_add(1, std::memory_order_relaxed);
            AppendServiceNotices(&notices);
        }
    }
    DrainParameterEvents(&notices);
    if (result) {
        ApplyParameterPoll(*result, &notices);
    }
    return notices;
}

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
        EndsWith(topic, SRV_CHANNEL_RES_SUFFIX) ||
        EndsWith(topic, PARAMETER_EVENT_CHANNEL_SUFFIX)) {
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
            return kPublicationSchemaConflict;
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
        id, Publication{encoding, type, std::move(codec), std::move(writer)});
    return nullptr;
}

const char* AutolinkControl::CheckPublicationTopology(
    Publication& publication) const {
    const auto revision =
        publication_topology_revision_->load(std::memory_order_acquire);
    if (publication.checked_revision != revision) {
        const auto endpoints =
            TopicEndpoints(publication.writer->GetChannelName());
        std::set<std::string_view> checked;
        publication.compatible = std::all_of(
            endpoints.begin(), endpoints.end(), [&](const auto& role) {
                const auto& type = role.message_type();
                if (type.empty() || type == kRawType) {
                    return true;
                }
                if (type != publication.type || !publication.codec) {
                    return false;
                }
                const auto& description = role.proto_desc();
                if (description.empty() ||
                    description == publication.codec->Description() ||
                    !checked.insert(description).second) {
                    return true;
                }
                const auto current = ProtobufSchema::Create(type, description);
                return current &&
                       publication.codec->MatchesInlineDefinition(*current);
            });
        publication.checked_revision = revision;
    }
    if (publication_topology_revision_->load(std::memory_order_acquire) !=
        revision) {
        return "Channel topology changed during publication. Retry the request.";
    }
    return publication.compatible ? nullptr : kPublicationSchemaConflict;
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
    auto& publication = it->second;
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
    }
    if (const auto* error = CheckPublicationTopology(publication)) {
        return Error(error);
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
        if (server.id() && !source.providers.count(server.id())) {
            // Service and channel discovery can arrive in either order.
            source = {};
        }
        auto old = service_catalog_.find(name);
        std::shared_ptr<const ProtobufSchema> request;
        std::shared_ptr<const ProtobufSchema> response;
        if (old != service_catalog_.end()) {
            if (SameService(source, old->second.source)) {
                continue;
            }
            if (SameServiceSchemas(source, old->second.source)) {
                request = old->second.request;
                response = old->second.response;
            }
            erase_service(old);
        }
        if (next_service_id_ == 0) {
            continue;
        }
        if (!request) {
            request =
                ProtobufSchema::Create(source.request.type, source.request.desc);
            response =
                ProtobufSchema::Create(source.response.type, source.response.desc);
        }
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
    std::lock_guard<std::mutex> lock(service_catalog_mutex_);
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
    uint32_t service_id = 0;
    uint32_t call_id = 0;
    if (is_binary) {
        service_id = request.at("serviceId").get<uint32_t>();
        call_id = request.at("callId").get<uint32_t>();
        std::lock_guard<std::mutex> lock(service_catalog_mutex_);
        const auto indexed = advertised_services_.find(service_id);
        if (indexed == advertised_services_.end()) {
            return Error("Service ID is no longer advertised");
        }
        name = indexed->second->first;
    } else {
        name = request.at("service").get<std::string>();
    }
    Json failure{{"op", "serviceCallFailure"}, {"service", name}};
    if (!services_.Allows(name)) {
        failure["message"] = "Service is not allowed";
        return failure;
    }
    const auto manager = service_discovery::TopologyManager::Instance()
                             ->service_manager();
    const auto& topology_revision = control_events_->service_topology_revision;
    const auto observed_revision = topology_revision.load(std::memory_order_acquire);
    if (!manager->HasService(name)) {
        failure["message"] = "Service is no longer available";
        return failure;
    }
    const auto current = FindServiceSchemas(name);
    std::shared_ptr<const ProtobufSchema> request_codec;
    std::shared_ptr<const ProtobufSchema> response_codec;
    {
        std::lock_guard<std::mutex> lock(service_catalog_mutex_);
        ServiceCatalog::const_iterator entry = service_catalog_.find(name);
        if (is_binary) {
            const auto indexed = advertised_services_.find(service_id);
            if (indexed == advertised_services_.end()) {
                return Error("Service ID is no longer advertised");
            }
            entry = indexed->second;
        } else {
            if (entry == service_catalog_.end() ||
                !SameService(current, entry->second.source)) {
                RefreshServices();
                entry = service_catalog_.find(name);
            }
            if (entry == service_catalog_.end()) {
                failure["message"] = "Request or response schema is unavailable";
                return failure;
            }
        }
        if (!SameService(current, entry->second.source)) {
            failure["message"] =
                "Service provider or schema has changed. Refresh the service catalog.";
            return failure;
        }
        request_codec = entry->second.request;
        response_codec = entry->second.response;
    }
    const auto encoding = request.value("encoding", "json");
    std::string bytes;
    bool valid = false;
    if (encoding == "json") {
        const auto json =
            is_binary ? std::move(binary) : request.at("value").dump();
        valid = request_codec->EncodeJson(json, &bytes) &&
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
                request_codec->Validate(bytes);
    }
    if (!valid) {
        failure["message"] = "Invalid service request";
        return failure;
    }
    auto native_request = std::make_shared<RawMessage>();
    native_request->message = std::move(bytes);
    bool timed_out = false;
    const auto provider_matches = [&] {
        if (!manager->HasService(name)) {
            return false;
        }
        if (is_binary) {
            std::lock_guard<std::mutex> lock(service_catalog_mutex_);
            if (!advertised_services_.count(service_id)) {
                return false;
            }
        }
        const auto revision = topology_revision.load(std::memory_order_acquire);
        if (revision == observed_revision) {
            return true;
        }
        return SameService(current, FindServiceSchemas(name)) &&
               revision == topology_revision.load(std::memory_order_acquire);
    };
    bool dispatch_checked = false;
    bool dispatch_rejected = false;
    const auto can_dispatch = [&] {
        dispatch_checked = true;
        dispatch_rejected = !provider_matches();
        return !dispatch_rejected;
    };
    const auto response = Call<RawMessage, RawMessage>(
        node_, name, std::move(native_request), deadline, &timed_out, cancelled,
        can_dispatch);
    if (cancelled && cancelled->load(std::memory_order_relaxed)) {
        return {};
    }
    if (dispatch_rejected || (!dispatch_checked && !provider_matches())) {
        failure["reason"] = "serviceChanged";
        failure["message"] =
            "Service provider or schema changed before dispatch. Refresh the service catalog.";
        return failure;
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
            ? response_codec->DecodeJson(response->message, &json)
            : response_codec->Validate(response->message);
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
                                 const std::function<bool(size_t)>& can_read,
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
    const auto metadata = request.find("metadataOnly");
    const bool metadata_only = metadata != request.end() &&
                               metadata->is_boolean() && metadata->get<bool>();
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
    const auto can_read_payload = [&](size_t size) {
        // The JSON envelope is accounted for when the actual frame is queued.
        return can_read(request_id ? bytes.size() + size : 4 * ((size + 2) / 3));
    };
    if (root_.Get() < 0) {
        error = "Asset access is disabled";
    } else if (!valid_uri) {
        error = "Expected an asset URI string";
    } else if (metadata != request.end() && !metadata->is_boolean()) {
        error = "Expected a boolean metadataOnly flag";
    } else if (metadata_only && (ranged || request_id)) {
        error = "Asset metadata requires a JSON request without a byte range";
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
                             can_read_payload, &total_size, &version,
                             metadata_only ? nullptr : &bytes)) {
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
                  {"message", error}};
    if (!metadata_only) {
        response["data"] = ok ? Base64Encode(bytes) : "";
    }
    if (ok) {
        response["version"] = std::move(version);
        if (range) {
            response["offset"] = range->offset;
        }
        if (range || metadata_only) {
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
                (names.empty() || names.count(name)) &&
                ParameterNode(nodes, name) == node && !visit(name, value)) {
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
    StagedParameterValues staged;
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
            if (ok && !event_readers_.count(node)) {
                if (parameter_watch_nodes_.count(name)) {
                    legacy_parameter_changes_[name] = ++parameter_change_sequence_;
                }
                NotifyParameterWrite(name, value.get(), notices, staged);
            }
        }
        results.push_back({{"name", name}, {"ok", ok}});
    }
    return {{"op", "setParametersResult"}, {"results", results}};
}

void AutolinkControl::NotifyParameterWrite(
    const std::string& name, const proto::Param* value,
    std::vector<ControlReply>* notices, StagedParameterValues& staged) {
    ParameterValue updated;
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
        auto& previous = watch->second;
        auto& latest = staged.try_emplace(&previous, previous).first->second;
        if (latest && *latest == *updated) {
            continue;
        }
        if (!payload) {
            payload = ParameterUpdatePayload(Json::array({*updated}));
        }
        // The same worker admits these notices before changing subscriptions.
        notices->push_back({id, payload, [slot = &previous, updated] {
                                *slot = updated;
                            }});
        latest = updated;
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
    if (!accepted.empty()) {
        RefreshParameterEventReaders(FindParameterNodes());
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
    const auto& op = request.at("op").get_ref<const std::string&>();
    if (op == "callService") {
        return CallService(request, std::move(binary), deadline, cancelled,
                           binary_reply);
    }
    auto& client = clients_[id];
    if (op == "advertise" || op == "unadvertise") {
        return ChangePublications(client, request, op == "advertise");
    }
    if (op == "publish") {
        return Publish(client, request, std::move(binary), cancelled);
    }
    if (op == "listServices") {
        return ListServices(request);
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

void AutolinkControl::AppendServiceNotices(std::vector<ControlReply>* notices) {
    struct ServiceNotices {
        std::shared_ptr<const std::string> removed;
        std::shared_ptr<const std::string> added;
        std::vector<uint32_t> removed_ids;
        std::vector<uint32_t> added_ids;
        bool removals_incomplete = false;
    };
    std::map<std::set<uint32_t>, std::shared_ptr<ServiceNotices>>
        payloads_by_catalog;
    for (auto& [id, client] : clients_) {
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
        notices->push_back({
            id, cached->removed ? cached->removed : cached->added,
            [this, id, payloads = cached, revision = service_catalog_revision_,
             advertised_count = advertised_services_.size()] {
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
                    state.announced_services.size() == advertised_count) {
                    state.service_catalog_revision = revision;
                }
            },
            cached->removed ? cached->added : nullptr,
            PollNoticeKind::ServiceCatalog});
    }
}

std::vector<ControlReply> AutolinkControl::PollServiceCatalog(
    const std::unordered_set<ClientId>& connected) {
    std::vector<ControlReply> notices;
    if (services_.Enabled() && !connected.empty()) {
        for (const auto id : connected) {
            clients_.try_emplace(id);
        }
        std::lock_guard<std::mutex> lock(service_catalog_mutex_);
        if (Clock::now() >= next_service_list_refresh_) {
            RefreshServices();
        }
        AppendServiceNotices(&notices);
    }
    return notices;
}

std::vector<ControlReply> AutolinkControl::Poll(
    const std::unordered_set<ClientId>& connected) {
    auto notices = PollServiceCatalog(connected);
    if (std::none_of(clients_.begin(), clients_.end(), [&](const auto& client) {
            return connected.count(client.first) && !client.second.watched.empty();
        })) {
        if (!event_readers_.empty() || !parameter_watch_nodes_.empty()) {
            RefreshParameterEventReaders({});
        }
        return notices;
    }
    RefreshParameterEventReaders(FindParameterNodes());
    StartParameterPoll();
    return notices;
}

void AutolinkControl::StartParameterPoll() {
    if (parameter_poll_worker_.valid()) {
        if (parameter_poll_worker_.wait_for(0ms) != std::future_status::ready) {
            return;
        }
        parameter_poll_worker_.get();
    }
    {
        std::lock_guard<std::mutex> lock(control_events_->mutex);
        if (control_events_->poll_result) {
            return;
        }
    }
    // An empty parameter name means the node needs a list read.
    std::map<std::string, std::string> watched_nodes;
    for (const auto& [name, node] : parameter_watch_nodes_) {
        if (!node.empty()) {
            const auto [target, first] = watched_nodes.try_emplace(node, name);
            if (!first) {
                target->second.clear();
            }
        }
    }
    std::vector<std::pair<std::string, std::string>> targets;
    auto next = watched_nodes.upper_bound(last_watch_node_);
    const auto max_nodes =
        std::min(watched_nodes.size(), kParameterPollNodesPerRound);
    for (size_t i = 0; i < max_nodes; ++i, ++next) {
        if (next == watched_nodes.end()) {
            next = watched_nodes.begin();
        }
        targets.emplace_back(next->first, next->second);
    }
    parameter_poll_worker_ = std::async(
        std::launch::async,
        [this, targets = std::move(targets), start = parameter_change_sequence_] {
            ParameterPollResult result;
            result.start_change = start;
            const auto budget_end = Clock::now() + kParameterPollBudget;
            for (const auto& [node, name] : targets) {
                if (Clock::now() >= budget_end ||
                    parameter_poll_cancelled_.load(std::memory_order_relaxed)) {
                    break;
                }
                const auto deadline = targets.size() > 1
                    ? std::min(budget_end, Clock::now() + kParameterPollNodeBudget)
                    : budget_end;
                auto& batch = result.batches.emplace_back();
                batch.node = node;
                batch.name = name;
                if (!name.empty()) {
                    batch.single =
                        ReadParameter(node, name, deadline, &parameter_poll_cancelled_);
                }
                if (!batch.single) {
                    batch.list =
                        ReadParameters(node, deadline, &parameter_poll_cancelled_);
                }
            }
            std::lock_guard<std::mutex> lock(control_events_->mutex);
            control_events_->poll_result.emplace(std::move(result));
            if (control_events_->wakeup) {
                control_events_->wakeup();
            }
        });
}

void AutolinkControl::ApplyParameterPoll(const ParameterPollResult& result,
                                         std::vector<ControlReply>* notices) {
    if (!result.batches.empty()) {
        last_watch_node_ = result.batches.back().node;
    }
    struct WatchedParameter {
        const proto::Param* latest = nullptr;
        const proto::ParameterVersion* version = nullptr;
        std::shared_ptr<const Json> value;
        size_t bytes = 0;
    };
    std::map<std::string, WatchedParameter> watched;
    for (const auto& [name, node] : parameter_watch_nodes_) {
        if (node.empty()) {
            watched.try_emplace(name);
        }
    }
    for (const auto& batch : result.batches) {
        if (batch.single) {
            const auto route = parameter_watch_nodes_.find(batch.name);
            if (route != parameter_watch_nodes_.end() && route->second == batch.node) {
                auto& sample = watched[batch.name];
                sample.version = &batch.single->version();
                sample.latest = batch.single->name().empty() ? nullptr
                                                             : batch.single.get();
            }
        } else if (batch.list) {
            for (const auto& [name, node] : parameter_watch_nodes_) {
                if (node == batch.node) {
                    watched[name].version = &batch.list->version();
                }
            }
            for (const auto& param : batch.list->param()) {
                const auto name = batch.node + "/" + param.name();
                const auto sample = watched.find(name);
                if (sample != watched.end() &&
                    sample->second.version == &batch.list->version()) {
                    sample->second.latest = &param;
                }
            }
        }
    }
    for (auto& [id, client] : clients_) {
        auto updates = Json::array();
        std::vector<std::pair<std::string, std::shared_ptr<const Json>>> accepted;
        // Allow for the fixed envelope and one comma per entry.
        size_t page_bytes = 64;
        const auto flush_page = [&] {
            notices->push_back({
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
            updates = Json::array();
            accepted.clear();
            page_bytes = 64;
        };
        for (auto& [name, previous] : client.watched) {
            const auto found = watched.find(name);
            if (found == watched.end()) {
                continue;
            }
            auto& current = found->second;
            const auto change = legacy_parameter_changes_.find(name);
            if (change != legacy_parameter_changes_.end() &&
                change->second > result.start_change &&
                (!current.version || !current.version->writer_id())) {
                continue;
            }
            if (current.version &&
                !ObserveParameterVersion(name, parameter_watch_nodes_.at(name),
                                         *current.version, false)) {
                continue;
            }
            if (!current.value) {
                EncodedParameter encoded;
                if (!current.latest) {
                    encoded.item = {{"name", name}, {"value", nullptr}};
                    encoded.bytes = encoded.item
                                        .dump(-1, ' ', false,
                                              Json::error_handler_t::replace)
                                        .size();
                } else {
                    encoded = EncodeParameter(name, *current.latest);
                }
                current.bytes = encoded.bytes;
                current.value =
                    previous && *previous == encoded.item
                        ? previous
                        : std::make_shared<const Json>(std::move(encoded.item));
            }
            if (current.value != previous &&
                (!previous || *current.value != *previous)) {
                const auto cost = current.bytes + 1;
                if (!updates.empty() &&
                    page_bytes + cost > kParameterUpdatePageTarget) {
                    flush_page();
                }
                page_bytes += cost;
                updates.push_back(*current.value);
                accepted.emplace_back(name, current.value);
            }
        }
        if (!updates.empty()) {
            flush_page();
        }
    }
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
