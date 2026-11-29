/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/cli/cmd_bridge.hpp"

int main(int argc, char** argv) {
    CLI::App app{"Autolink WebSocket bridge"};
    autolink::tools::ConfigureBridge(app);
    CLI11_PARSE(app, argc, argv);
    return 0;
}
