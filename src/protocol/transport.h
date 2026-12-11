#pragma once
#include "protocol/access.h"
#include <fstream>
#include <iterator>

namespace rbc {
inline std::string ReadSecret(const std::string& path, std::size_t limit = 1024 * 1024) {
  std::ifstream input(path, std::ios::binary);
  if (!input) throw std::runtime_error("cannot open credential file: " + path);
  std::string text;
  char chunk[4096];
  while (input.read(chunk, sizeof(chunk)) || input.gcount()) {
    text.append(chunk, static_cast<std::size_t>(input.gcount()));
    if (text.size() > limit) throw std::runtime_error("credential file exceeds limit");
  }
  if (!input.eof()) throw std::runtime_error("cannot read credential file: " + path);
  return text;
}
inline std::string ReadToken(const std::string& path) {
  auto text = ReadSecret(path, 4096);
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
  if (text.size() < 32 || text.find_first_of(" \t\r\n") != std::string::npos)
    throw std::runtime_error("token must contain at least 32 non-whitespace characters");
  return text;
}
inline std::shared_ptr<grpc::ServerCredentials> ServerCredentials(
    const std::string& listen, const std::string& cert, const std::string& key,
    const AccessPolicy& access) {
  const bool loopback = listen.starts_with("127.0.0.1:") || listen.starts_with("[::1]:");
  if (cert.empty() != key.empty()) throw std::runtime_error("TLS requires both certificate and key");
  const bool authenticated = !access.read_token.empty() || !access.write_token.empty();
  if (!access.read_token.empty() && access.read_token == access.write_token)
    throw std::runtime_error("read and write roles must have different tokens");
  if (cert.empty()) {
    if (!loopback || authenticated)
      throw std::runtime_error("plaintext is allowed only on loopback without bearer tokens; configure TLS");
    return grpc::InsecureServerCredentials();
  }
  if (!authenticated) throw std::runtime_error("TLS deployment requires at least one role token");
  grpc::SslServerCredentialsOptions options;
  options.pem_key_cert_pairs.push_back({ReadSecret(key), ReadSecret(cert)});
  return grpc::SslServerCredentials(options);
}
}
