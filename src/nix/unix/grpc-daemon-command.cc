///@file

#include "grpc-daemon.hh"

#include "nix/cmd/command.hh"

namespace nix {

struct CmdGrpcDaemon : StoreConfigCommand
{
    std::filesystem::path socketPath = "/nix/var/nix/grpc.sock";

    CmdGrpcDaemon()
    {
        addFlag({
            .longName = "socket-path",
            .description = "Path to the private UNIX-domain gRPC socket.",
            .labels = {"path"},
            .handler = {[&](std::filesystem::path path) { socketPath = std::move(path); }},
        });
    }

    std::string description() override
    {
        return "run the experimental gRPC Store API endpoint";
    }

    Category category() override
    {
        return catUtility;
    }

    std::string doc() override
    {
        return R"(
          Start a local gRPC endpoint exposing Nix Store operations to
          independent frontends. The endpoint accepts Nix derivations serialized
          as ATerm and native Nix derived paths; it does not accept BuildKit LLB.

          The UNIX socket is created with mode 0600. This initial implementation
          is intentionally local and owner-only; it does not yet share the
          nix-daemon allowed-users/trusted-users policy.
        )";
    }

    void run(ref<StoreConfig> storeConfig) override
    {
        runGrpcDaemon(std::move(storeConfig), socketPath);
    }
};

static auto rCmdGrpcDaemon = registerCommand2<CmdGrpcDaemon>({"grpc-daemon"});

} // namespace nix
