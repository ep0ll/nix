///@file

#include "grpc-daemon.hh"

#include "nix/util/error.hh"

namespace nix {

void runGrpcDaemon(ref<StoreConfig>, const std::filesystem::path &)
{
    throw UsageError(
        "the gRPC Store API was not built; install protobuf, grpc++, protoc and grpc_cpp_plugin, then reconfigure Nix");
}

} // namespace nix
