#pragma once

#include <filesystem>

#include "nix/store/store-api.hh"

namespace nix {

// Run the optional gRPC Store endpoint. The command owns its lifetime and
// opens an independent Store connection from the supplied configuration.
void runGrpcDaemon(ref<StoreConfig> storeConfig, const std::filesystem::path & socketPath);

} // namespace nix
