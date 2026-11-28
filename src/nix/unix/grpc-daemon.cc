///@file

#include "grpc-daemon.hh"

#include "nix/fetchers/attrs.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/fetchers/fetchers.hh"
#include "nix/store/build-result.hh"
#include "nix/store/derivations.hh"
#include "nix/store/derived-path.hh"
#include "nix/store/outputs-spec.hh"
#include "nix/util/error.hh"
#include "nix/util/finally.hh"

#include "nix_daemon.grpc.pb.h"

#include <grpcpp/grpcpp.h>

#include <filesystem>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

namespace nix {
namespace {

using namespace nix::daemon::v1;

grpc::Status invalidArgument(const std::exception & error)
{
    return {grpc::StatusCode::INVALID_ARGUMENT, error.what()};
}

std::optional<BuildMode> toBuildMode(daemon::v1::BuildMode mode)
{
    switch (mode) {
    case daemon::v1::BUILD_MODE_NORMAL:
        return bmNormal;
    case daemon::v1::BUILD_MODE_CHECK:
        return bmCheck;
    case daemon::v1::BUILD_MODE_REPAIR:
        return std::nullopt;
    default:
        return std::nullopt;
    }
}

void appendPaths(const Store & store, const StorePathSet & paths, google::protobuf::RepeatedPtrField<std::string> * out)
{
    for (const auto & path : paths)
        out->Add(store.printStorePath(path));
}

void appendBuildResults(
    const Store & store,
    const std::vector<KeyedBuildResult> & results,
    google::protobuf::RepeatedPtrField<daemon::v1::BuildResult> * out)
{
    for (const auto & result : results) {
        auto * item = out->Add();
        item->set_derived_path(result.path.to_string(store));
        item->set_times_built(result.timesBuilt);
        item->set_start_time_unix(static_cast<int64_t>(result.startTime));
        item->set_stop_time_unix(static_cast<int64_t>(result.stopTime));

        if (const auto * success = result.tryGetSuccess()) {
            item->set_success(true);
            item->set_success_status(static_cast<int32_t>(success->status));
            for (const auto & [name, output] : success->builtOutputs) {
                auto * built = item->add_outputs();
                built->set_name(name);
                built->set_path(store.printStorePath(output.outPath));
            }
        } else if (const auto * failure = result.tryGetFailure()) {
            item->set_success(false);
            item->set_failure_status(static_cast<int32_t>(failure->status));
            item->set_failure_message(failure->what());
        }
    }
}

class NixDaemonService final : public daemon::v1::NixDaemon::Service
{
    ref<Store> store;

    grpc::Status build(
        const std::vector<DerivedPath> & paths,
        daemon::v1::BuildMode requestedMode,
        google::protobuf::RepeatedPtrField<daemon::v1::BuildResult> * results)
    {
        auto mode = toBuildMode(requestedMode);
        if (!mode)
            return {grpc::StatusCode::PERMISSION_DENIED, "repair builds are not exposed by this unprivileged API"};

        auto built = store->buildPathsWithResults(paths, *mode);
        appendBuildResults(*store, built, results);
        return grpc::Status::OK;
    }

public:
    explicit NixDaemonService(ref<Store> store)
        : store(std::move(store))
    {
    }

    grpc::Status Info(
        grpc::ServerContext *,
        const InfoRequest *,
        InfoResponse * response) override
    {
        response->set_daemon_version("nix-grpc-store-api/0.1");
        response->set_store_dir(store->storeDir);
        response->set_store_uri(store->config.getReference().render());
        response->add_capabilities("aterm-derivations");
        response->add_capabilities("derived-paths");
        response->add_capabilities("build-results");
        response->add_capabilities("query-missing");
        response->add_capabilities("fetcher-url");
        return grpc::Status::OK;
    }

    grpc::Status WriteDerivation(
        grpc::ServerContext *,
        const WriteDerivationRequest * request,
        WriteDerivationResponse * response) override
    {
        try {
            if (request->name().empty())
                return {grpc::StatusCode::INVALID_ARGUMENT, "derivation name is required"};
            auto drv = parseDerivation(*store, std::string(request->aterm()), request->name());
            auto path = store->writeDerivation(drv);
            response->set_derivation_path(store->printStorePath(path));
            return grpc::Status::OK;
        } catch (const std::exception & error) {
            return invalidArgument(error);
        }
    }

    grpc::Status ReadDerivation(
        grpc::ServerContext *,
        const ReadDerivationRequest * request,
        ReadDerivationResponse * response) override
    {
        try {
            auto path = store->parseStorePath(request->derivation_path());
            auto drv = store->readDerivation(path);
            response->set_name(std::string(Derivation::nameFromPath(path)));
            response->set_aterm(drv.unparse(*store, false));
            return grpc::Status::OK;
        } catch (const std::exception & error) {
            return invalidArgument(error);
        }
    }

    grpc::Status Solve(
        grpc::ServerContext *,
        const SolveRequest * request,
        SolveResponse * response) override
    {
        try {
            std::vector<DerivedPath> paths;
            paths.reserve(static_cast<size_t>(request->derivations_size() + request->derived_paths_size()));

            for (const auto & input : request->derivations()) {
                if (input.name().empty())
                    return {grpc::StatusCode::INVALID_ARGUMENT, "each derivation requires a name"};
                auto drv = parseDerivation(*store, std::string(input.aterm()), input.name());
                auto drvPath = store->writeDerivation(drv);
                response->add_derivation_paths(store->printStorePath(drvPath));

                auto outputs = OutputsSpec::parse(input.outputs().empty() ? "*" : input.outputs());
                paths.emplace_back(DerivedPath::Built{
                    .drvPath = makeConstantStorePathRef(drvPath),
                    .outputs = std::move(outputs),
                });
            }

            for (const auto & path : request->derived_paths())
                paths.push_back(DerivedPath::parse(*store, path));

            if (paths.empty())
                return {grpc::StatusCode::INVALID_ARGUMENT, "Solve requires at least one derivation or derived path"};

            return build(paths, request->build_mode(), response->mutable_results());
        } catch (const std::exception & error) {
            return invalidArgument(error);
        }
    }

    grpc::Status Build(
        grpc::ServerContext *,
        const BuildRequest * request,
        BuildResponse * response) override
    {
        try {
            std::vector<DerivedPath> paths;
            paths.reserve(static_cast<size_t>(request->derived_paths_size()));
            for (const auto & path : request->derived_paths())
                paths.push_back(DerivedPath::parse(*store, path));
            if (paths.empty())
                return {grpc::StatusCode::INVALID_ARGUMENT, "Build requires at least one derived path"};
            return build(paths, request->build_mode(), response->mutable_results());
        } catch (const std::exception & error) {
            return invalidArgument(error);
        }
    }

    grpc::Status IsValidPath(
        grpc::ServerContext *,
        const IsValidPathRequest * request,
        IsValidPathResponse * response) override
    {
        try {
            response->set_valid(store->isValidPath(store->parseStorePath(request->store_path())));
            return grpc::Status::OK;
        } catch (const std::exception & error) {
            return invalidArgument(error);
        }
    }

    grpc::Status QueryPathInfo(
        grpc::ServerContext *,
        const QueryPathInfoRequest * request,
        QueryPathInfoResponse * response) override
    {
        try {
            auto path = store->parseStorePath(request->store_path());
            try {
                auto info = store->queryPathInfo(path);
                response->set_valid(true);
                response->set_store_path(store->printStorePath(info->path));
                if (info->deriver)
                    response->set_deriver(store->printStorePath(*info->deriver));
                response->set_nar_hash(info->narHash.to_string(HashFormat::Base16, false));
                response->set_nar_size(info->narSize);
                appendPaths(*store, info->references, response->mutable_references());
                return grpc::Status::OK;
            } catch (const InvalidPath &) {
                response->set_valid(false);
                return grpc::Status::OK;
            }
        } catch (const std::exception & error) {
            return invalidArgument(error);
        }
    }

    grpc::Status QueryMissing(
        grpc::ServerContext *,
        const QueryMissingRequest * request,
        QueryMissingResponse * response) override
    {
        try {
            std::vector<DerivedPath> paths;
            paths.reserve(static_cast<size_t>(request->derived_paths_size()));
            for (const auto & path : request->derived_paths())
                paths.push_back(DerivedPath::parse(*store, path));
            auto missing = store->queryMissing(paths);
            appendPaths(*store, missing.willBuild, response->mutable_will_build());
            appendPaths(*store, missing.willSubstitute, response->mutable_will_substitute());
            appendPaths(*store, missing.unknown, response->mutable_unknown());
            response->set_download_size(missing.downloadSize);
            response->set_nar_size(missing.narSize);
            return grpc::Status::OK;
        } catch (const std::exception & error) {
            return invalidArgument(error);
        }
    }

    grpc::Status EnsurePath(
        grpc::ServerContext *,
        const EnsurePathRequest * request,
        EnsurePathResponse *) override
    {
        try {
            store->ensurePath(store->parseStorePath(request->store_path()));
            return grpc::Status::OK;
        } catch (const std::exception & error) {
            return invalidArgument(error);
        }
    }

    grpc::Status AddTempRoot(
        grpc::ServerContext *,
        const AddTempRootRequest * request,
        AddTempRootResponse *) override
    {
        try {
            store->addTempRoot(store->parseStorePath(request->store_path()));
            return grpc::Status::OK;
        } catch (const std::exception & error) {
            return invalidArgument(error);
        }
    }

    grpc::Status FetchInput(
        grpc::ServerContext *,
        const FetchInputRequest * request,
        FetchInputResponse * response) override
    {
        try {
            fetchers::Settings settings;
            auto input = fetchers::Input::fromURL(settings, request->url());
            auto [path, lockedInput] = input.fetchToStore(settings, *store);
            response->set_store_path(store->printStorePath(path));
            response->set_locked_url(lockedInput.toURLString());
            response->set_locked_attrs_json(fetchers::attrsToJSON(lockedInput.toAttrs()).dump());
            return grpc::Status::OK;
        } catch (const std::exception & error) {
            return invalidArgument(error);
        }
    }
};

} // namespace

void runGrpcDaemon(ref<StoreConfig> storeConfig, const std::filesystem::path & socketPath)
{
    if (socketPath.empty() || !socketPath.is_absolute())
        throw UsageError("the gRPC socket path must be an absolute path");

    std::filesystem::create_directories(socketPath.parent_path());

    struct stat existing
    {};
    if (::lstat(socketPath.c_str(), &existing) == 0) {
        if (!S_ISSOCK(existing.st_mode))
            throw Error("refusing to replace non-socket path '%s'", socketPath.string());
        if (::unlink(socketPath.c_str()) != 0)
            throw SysError("removing stale gRPC socket '%s'", socketPath.string());
    }

    auto store = storeConfig->openStore();
    store->init();

    NixDaemonService service(store);
    grpc::ServerBuilder builder;
    builder.AddListeningPort(std::string("unix://") + socketPath.string(), grpc::InsecureServerCredentials());
    builder.RegisterService(&service);

    auto server = builder.BuildAndStart();
    if (!server)
        throw Error("failed to start Nix gRPC Store endpoint at '%s'", socketPath.string());

    if (::chmod(socketPath.c_str(), S_IRUSR | S_IWUSR) != 0) {
        server->Shutdown();
        throw SysError("setting permissions on gRPC socket '%s'", socketPath.string());
    }

    printInfo("Nix gRPC Store endpoint listening on %s (socket mode 0600)", socketPath.string());
    server->Wait();
}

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
