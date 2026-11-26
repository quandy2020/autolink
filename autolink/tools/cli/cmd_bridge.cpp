/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/cli/cmd_bridge.hpp"

#include <csignal>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "autolink/init.hpp"
#include "autolink/state.hpp"
#include "autolink/tools/bridge/bridge_app.hpp"
#include "autolink/tools/bridge/foxglove_common.hpp"

namespace {

std::shared_ptr<autolink::tools::BridgeApp> g_bridge_app;

void OnBridgeSignal(int) {
    autolink::SetState(autolink::STATE_SHUTTING_DOWN);
    if (g_bridge_app) {
        g_bridge_app->Stop();
    }
}

}  // namespace

namespace autolink {
namespace tools {

void SetupBridge(CLI::App& app) {
    auto* bridge =
        app.add_subcommand("bridge", "Foxglove WebSocket bridge");
    auto options = std::make_shared<foxglove::BridgeOptions>();
    bridge->add_option("--host", options->host, "Bind address")
        ->capture_default_str();
    bridge->add_option("-p,--port", options->port, "WebSocket port")
        ->capture_default_str();
    bridge->add_option("--encoding", options->encoding,
                       "Payload encoding: protobuf or json")
        ->capture_default_str();
    bridge->add_option("--name", options->server_name,
                       "Foxglove serverInfo name")
        ->capture_default_str();

    bridge->callback([options]() {
        if (options->encoding != "protobuf" && options->encoding != "json") {
            std::cout << "encoding must be protobuf or json\n";
            throw CLI::RuntimeError(1);
        }

        Init("autolink_bridge");
        signal(SIGINT, OnBridgeSignal);
        signal(SIGTERM, OnBridgeSignal);

        g_bridge_app = std::make_shared<BridgeApp>(*options);
        if (!g_bridge_app->Start()) {
            std::cout << "Failed to start Foxglove bridge\n";
            throw CLI::RuntimeError(1);
        }

        std::cout << "Foxglove bridge running at ws://" << options->host << ":"
                  << options->port << " (encoding=" << options->encoding
                  << ")\n"
                  << "Press Ctrl+C to stop.\n";

        while (OK() && g_bridge_app->IsRunning()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        g_bridge_app->Stop();
        g_bridge_app.reset();
    });
}

}  // namespace tools
}  // namespace autolink
