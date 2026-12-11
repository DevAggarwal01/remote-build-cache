#include "protocol/services.h"
#include "protocol/control.h"
#include "protocol/transport.h"
#include "protocol/edge.h"
#include "protocol/runs.h"

#include <grpcpp/grpcpp.h>
#include <pthread.h>
#include <signal.h>

#include <charconv>
#include <iostream>

namespace {
std::uint64_t Number(const std::string& value) {
  std::uint64_t number = 0;
  const auto result = std::from_chars(value.data(), value.data() + value.size(), number);
  if (result.ec != std::errc{} || result.ptr != value.data() + value.size())
    throw std::runtime_error("expected an unsigned integer: " + value);
  return number;
}
}
int main(int argc, char** argv) {
  try {
    rbc::StoreOptions options;
    options.root = "out/cache";
    std::string listen = "127.0.0.1:9092";
    std::string cert, key;
    std::string upstream_address, upstream_ca, upstream_token;
    std::uint64_t upstream_rate = 12500000;
    rbc::AccessPolicy access;
    bool observations = false;
    bool scrub = false;
    for (int i = 1; i < argc; ++i) {
      const std::string argument = argv[i];
      if (argument == "--scrub") { scrub = true; continue; }
      if (argument == "--help") {
        std::cout << "rbc_server [--root PATH] [--listen HOST:PORT] [--budget-bytes N] "
                     "[--free-space-floor-bytes N] [--eviction lru|cost|off] "
                     "[--accept-observations true|false] [--tls-cert FILE] [--tls-key FILE] "
                     "[--read-token-file FILE] [--write-token-file FILE] [--scrub]\n";
        std::cout << "Edge mode: --upstream HOST:PORT [--upstream-ca FILE] [--upstream-token-file FILE] "
                     "[--upstream-bytes-per-second N]\n";
        return 0;
      }
      if (i + 1 == argc) throw std::runtime_error("missing value for " + argument);
      const std::string value = argv[++i];
      if (argument == "--root") options.root = value;
      else if (argument == "--listen") listen = value;
      else if (argument == "--budget-bytes") options.budget_bytes = Number(value);
      else if (argument == "--free-space-floor-bytes") options.free_space_floor_bytes = Number(value);
      else if (argument == "--tls-cert") cert = value;
      else if (argument == "--tls-key") key = value;
      else if (argument == "--read-token-file") access.read_token = rbc::ReadToken(value);
      else if (argument == "--write-token-file") access.write_token = rbc::ReadToken(value);
      else if (argument == "--upstream") upstream_address = value;
      else if (argument == "--upstream-ca") upstream_ca = value;
      else if (argument == "--upstream-token-file") upstream_token = rbc::ReadToken(value);
      else if (argument == "--upstream-bytes-per-second") {
        upstream_rate = Number(value);
        if (!upstream_rate) throw std::runtime_error("upstream bandwidth must be positive");
      }
      else if (argument == "--accept-observations") {
        if (value != "true" && value != "false") throw std::runtime_error("expected true or false");
        observations = value == "true";
      }
      else if (argument == "--eviction") {
        if (value != "lru" && value != "cost" && value != "off")
          throw std::runtime_error("eviction must be lru, cost or off");
        options.eviction_enabled = value == "lru";
        if (value == "cost") { options.eviction_enabled = true; options.cost_aware = true; }
      }
      else throw std::runtime_error("unknown argument: " + argument);
    }
    // Block before gRPC creates worker threads; sigwait handles shutdown safely.
    sigset_t signals;
    sigemptyset(&signals); sigaddset(&signals, SIGINT); sigaddset(&signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0)
      throw std::runtime_error("cannot configure shutdown signals");
    auto credentials = rbc::ServerCredentials(listen, cert, key, access);
    std::shared_ptr<grpc::Channel> upstream;
    if (!upstream_address.empty()) {
      std::shared_ptr<grpc::ChannelCredentials> transport = grpc::InsecureChannelCredentials();
      if (!upstream_ca.empty()) {
        grpc::SslCredentialsOptions ssl; ssl.pem_root_certs = rbc::ReadSecret(upstream_ca);
        transport = grpc::SslCredentials(ssl);
      } else if (!upstream_address.starts_with("127.0.0.1:") || !upstream_token.empty())
        throw std::runtime_error("edge requires --upstream-ca outside unauthenticated loopback");
      upstream = grpc::CreateChannel(upstream_address, transport);
      options.read_grace = std::chrono::milliseconds(0);
      options.upload_protection = std::chrono::milliseconds(0);
      options.cost_aware = false;
    }
    rbc::Store store(options);
    if (scrub) { std::cout << "corrupt_blobs_removed=" << store.Scrub() << '\n'; return 0; }
    std::unique_ptr<rbc::Services> services;
    if (upstream) services = std::make_unique<rbc::Edge>(store, upstream, access, upstream_token);
    else services = std::make_unique<rbc::Services>(store, access);
    std::unique_ptr<rbc::Control> control;
    if (upstream) control = std::make_unique<rbc::Runs>(store, access, upstream, upstream_token,
        listen.substr(0, listen.rfind(':')), credentials, options.budget_bytes, static_cast<double>(upstream_rate));
    else control = std::make_unique<rbc::Control>(store, access, observations);
    grpc::ServerBuilder builder;
    builder.SetMaxReceiveMessageSize(8 * 1024 * 1024);
    builder.SetMaxSendMessageSize(8 * 1024 * 1024);
    int port = 0;
    builder.AddListeningPort(listen, credentials, &port);
    services->Register(builder);
    builder.RegisterService(control.get());
    auto server = builder.BuildAndStart();
    if (!server || port == 0) throw std::runtime_error("cannot bind " + listen);
    std::cout << "listening=" << listen << " port=" << port << " root=" << options.root
              << " payload_bytes=" << store.used_bytes() << std::endl;
    int signal = 0;
    sigwait(&signals, &signal);
    server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(5));
    server->Wait();
    const auto policy = store.policy_stats();
    std::cout << "action_hits=" << services->action_hits << " action_misses=" << services->action_misses
              << " blob_reads=" << services->blob_reads << " blob_writes=" << services->blob_writes
              << " evicted_actions=" << store.evicted_actions()
              << " policy_evaluations=" << policy.evaluations << " policy_fallbacks=" << policy.fallbacks
              << " policy_nanoseconds=" << policy.nanoseconds
              << " payload_bytes=" << store.used_bytes() << std::endl;
    if (auto* edge = dynamic_cast<rbc::Edge*>(services.get()))
      std::cout << "edge_hits=" << edge->local_hits << " edge_fills=" << edge->fills
                << " upstream_bytes=" << edge->upstream_bytes << " bypasses=" << edge->bypasses << std::endl;
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "rbc_server: " << error.what() << '\n';
    return 1;
  }
}
