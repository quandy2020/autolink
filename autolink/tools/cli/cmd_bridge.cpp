/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/cli/cmd_bridge.hpp"

#include <csignal>
#include <iostream>
#include <memory>

#include "autolink/init.hpp"
#include "autolink/state.hpp"
#include "autolink/tools/bridge/bridge_app.hpp"

namespace autolink {
namespace tools {
namespace {

volatile std::sig_atomic_t stop_requested = 0;

void OnSignal(int) {
    stop_requested = 1;
}

struct RuntimeCleanup {
    ~RuntimeCleanup() {
        Clear();
    }
};

void RunBridge(const bridge::BridgeOptions& options) {
    if (!Init("autolink_bridge")) {
        throw CLI::RuntimeError(1);
    }
    RuntimeCleanup cleanup;
    stop_requested = 0;
    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);

    BridgeApp bridge(options);
    if (!bridge.Start()) {
        std::cerr << "Failed to start Autolink bridge\n";
        throw CLI::RuntimeError(1);
    }
    const char* protocols = options.subprotocol == "foxglove"
                                ? bridge::kFoxgloveSubprotocol
                                : bridge::kSubprotocol;
    std::cout << "Autolink bridge listening on "
              << (options.tls_certificate.empty() ? "ws://" : "wss://")
              << options.host << ':' << options.port << " (" << options.encoding
              << ", " << protocols << ")\n"
              << std::flush;
    while (!stop_requested && OK()) {
        bridge.Refresh();
        bridge.WaitForWork();
    }
}
}  // namespace

void ConfigureBridge(CLI::App& app) {
    auto options = std::make_shared<bridge::BridgeOptions>();
    app.add_option("--host", options->host, "Bind address")
        ->capture_default_str();
    app.add_option("-p,--port", options->port, "WebSocket port")
        ->check(CLI::Range(1, 65535))
        ->capture_default_str();
    app.add_option("--encoding", options->encoding, "Payload encoding")
        ->check(CLI::IsMember({"protobuf", "json"}))
        ->capture_default_str();
    app.add_option("--protocol", options->subprotocol,
                   "Subprotocol to offer: autolink or foxglove")
        ->check(CLI::IsMember({"autolink", "foxglove"}))
        ->capture_default_str();
    app.add_option("--name", options->server_name, "Name shown to clients")
        ->capture_default_str();
    app.add_option("--capability", options->capabilities,
                   "Expose only selected optional capabilities (repeatable)");
    app.add_option("--topic-whitelist", options->topic_whitelist,
                   "Full-match topic regular expressions (repeatable)");
    app.add_option(
        "--service-whitelist", options->service_whitelist,
        "Full-match service regular expressions for the graph (repeatable)");
    app.add_option("--call-service-whitelist", options->call_service_whitelist,
                   "Services remote clients may call (repeatable)");
    app.add_option("--client-topic-whitelist", options->client_topic_whitelist,
                   "Topics remote clients may publish (repeatable)");
    app.add_option("--parameter-whitelist", options->parameter_whitelist,
                   "Parameters remote clients may access (repeatable)");
    app.add_flag("--allow-parameter-write", options->allow_parameter_write,
                 "Allow writes to whitelisted parameters");
    app.add_option(
           "--descriptor-set", options->descriptor_set,
           "Protobuf FileDescriptorSet containing service and topic types")
        ->check(CLI::ExistingFile);
    app.add_option("--asset-root", options->asset_root,
                   "Directory for asset:// and package:// requests")
        ->check(CLI::ExistingDirectory);
    app.add_option("--asset-uri-allowlist", options->asset_uri_allowlist,
                   "Full-match resource URI regular expressions (repeatable)");
    app.add_option(
        "--allowed-origin", options->allowed_origins,
        "Exact HTTP(S) origin for browser WebSocket handshakes (repeatable)");
    app.add_option("--tls-certificate", options->tls_certificate,
                   "PEM certificate chain and private key for WSS")
        ->check(CLI::ExistingFile);
    app.add_option("--auth-token-file", options->auth_token_file,
                   "File containing the bearer token for WebSocket handshakes")
        ->check(CLI::ExistingFile);
    app.add_flag("--allow-browser-token", options->allow_browser_token,
                 "Accept a browser token offered during a WSS handshake");
    app.add_flag("--publish-time", options->publish_time,
                 "Send Autolink clock frames");
    app.add_flag("--allow-raw-topics", options->allow_raw_topics,
                 "Advertise native RawMessage topics as raw bytes");
    app.add_flag("--allow-raw-publish", options->allow_raw_publish,
                 "Allow raw publishing on client topic allowlist");
    app.add_option("--send-buffer-limit", options->send_buffer_limit,
                   "Data frame bytes queued or being sent per WebSocket client")
        ->check(CLI::Range(size_t{1024}, size_t{1'000'000'000}))
        ->capture_default_str();
    app.add_flag("--prioritize-control", options->prioritize_control,
                 "Send up to eight queued control frames per data frame");
    app.add_option("--send-timeout-ms", options->send_timeout_ms,
                   "Maximum write time for a WebSocket frame in milliseconds")
        ->check(CLI::Range(bridge::BridgeOptions::kMinSendTimeoutMs,
                           bridge::BridgeOptions::kMaxSendTimeoutMs))
        ->capture_default_str();
    app.add_option("--num-threads", options->num_threads,
                   "WebSocket worker threads")
        ->check(CLI::Range(1, 64))
        ->capture_default_str();
    app.add_option("--service-threads", options->service_threads,
                   "Workers for concurrent service calls")
        ->check(CLI::Range(1u, bridge::BridgeOptions::kMaxServiceThreads))
        ->capture_default_str();
    app.add_option("--max-clients", options->max_clients,
                   "Maximum WebSocket clients (0 uses the worker limit)")
        ->check(CLI::Range(0, 64))
        ->capture_default_str();
    app.add_flag("!--no-connection-graph", options->connection_graph,
                 "Disable connection graph queries");
    app.callback([options] { RunBridge(*options); });
}

void SetupBridge(CLI::App& app) {
    ConfigureBridge(*app.add_subcommand("bridge", "Autolink WebSocket bridge"));
}

}  // namespace tools
}  // namespace autolink
