/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include <csignal>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include <CLI/CLI.hpp>

#include "autolink/init.hpp"
#include "autolink/state.hpp"
#include "autolink/tools/bridge/bridge_app.hpp"
#include "autolink/tools/bridge/foxglove_common.hpp"

namespace {

std::shared_ptr<autolink::tools::BridgeApp> g_app;

void OnSignal(int) {
    autolink::SetState(autolink::STATE_SHUTTING_DOWN);
    if (g_app) {
        g_app->Stop();
    }
}

}  // namespace

int main(int argc, char** argv) {
    CLI::App app{"Autolink Foxglove WebSocket bridge"};
    autolink::tools::foxglove::BridgeOptions options;
    app.add_option("--host", options.host, "Bind address")
        ->capture_default_str();
    app.add_option("-p,--port", options.port, "WebSocket port")
        ->capture_default_str();
    app.add_option("--encoding", options.encoding,
                   "Payload encoding: protobuf or json")
        ->capture_default_str();
    app.add_option("--name", options.server_name, "Foxglove serverInfo name")
        ->capture_default_str();
    CLI11_PARSE(app, argc, argv);

    if (options.encoding != "protobuf" && options.encoding != "json") {
        std::cerr << "encoding must be protobuf or json\n";
        return 1;
    }

    autolink::Init("autolink_bridge");
    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);

    g_app = std::make_shared<autolink::tools::BridgeApp>(options);
    if (!g_app->Start()) {
        std::cerr << "Failed to start Foxglove bridge\n";
        return 1;
    }

    std::cout << "Foxglove bridge running at ws://" << options.host << ":"
              << options.port << " (encoding=" << options.encoding << ")\n"
              << "Press Ctrl+C to stop.\n";

    while (autolink::OK() && g_app->IsRunning()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    g_app->Stop();
    g_app.reset();
    return 0;
}
