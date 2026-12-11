#pragma once
#include <grpcpp/grpcpp.h>
#include <openssl/crypto.h>
#include <string>

namespace rbc {
struct AccessPolicy {
  std::string read_token, write_token;
  grpc::Status Check(grpc::ServerContext* context, bool write) const {
    if (read_token.empty() && write_token.empty()) return grpc::Status::OK;
    const auto found = context->client_metadata().find("authorization");
    if (found == context->client_metadata().end())
      return {grpc::StatusCode::UNAUTHENTICATED, "bearer token required"};
    const std::string supplied(found->second.data(), found->second.size());
    const auto matches = [&](const std::string& token) {
      const auto expected = "Bearer " + token;
      return !token.empty() && supplied.size() == expected.size() &&
             CRYPTO_memcmp(supplied.data(), expected.data(), expected.size()) == 0;
    };
    if (matches(write_token) || (!write && matches(read_token))) return grpc::Status::OK;
    if (write && matches(read_token))
      return {grpc::StatusCode::PERMISSION_DENIED, "writer role required"};
    return {grpc::StatusCode::UNAUTHENTICATED, "invalid bearer token"};
  }
};
}
