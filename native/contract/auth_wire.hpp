#pragma once
#include "native/contract/service_wire.hpp"
#include "native/service/common_worker.hpp"
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef PAL_SHELL_HAS_OPENSSL
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif

namespace pal::shell::contract::auth_wire {
namespace w = portal::wire;
namespace rpc = portal::typed_rpc;
namespace wire = contract::wire_projection;
inline constexpr std::uint32_t protocol_version = 4;

struct HelloWire {
  std::uint32_t protocol_version = auth_wire::protocol_version;
};

struct HelloReplyWire {
  std::uint32_t protocol_version = auth_wire::protocol_version;
  std::string worker_id;
  std::string epoch;
  std::string nonce;
};

struct AuthWire {
  std::string client_id;
  std::string signature_hex;
};

struct AuthReplyWire {
  bool ok = false;
  w::option<wire::FailureWire> failure{};
};

// Fixed cold boundary for Pal-owned file contracts and protected helpers.
// Ordinary process operations use shell_service.def's typed records instead.
struct BoundaryWire {
  std::string method;
  std::string payload;
};
struct BoundaryReplyWire {
  std::string payload;
  w::option<wire::FailureWire> failure{};
};

inline std::string to_hex(std::uint8_t const* data, std::size_t size) {
  static constexpr char hex[] = "0123456789abcdef";
  std::string out;
  out.reserve(size * 2);
  for(std::size_t i = 0; i < size; ++i) {
    out.push_back(hex[(data[i] >> 4) & 0xfu]);
    out.push_back(hex[data[i] & 0xfu]);
  }
  return out;
}

inline bool from_hex(std::string_view hex, std::uint8_t* out, std::size_t expected_bytes) noexcept {
  if(hex.size() != expected_bytes * 2) return false;
  auto nibble = [](char c) noexcept -> int {
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for(std::size_t i = 0; i < expected_bytes; ++i) {
    const int hi = nibble(hex[i * 2]);
    const int lo = nibble(hex[i * 2 + 1]);
    if(hi < 0 || lo < 0) return false;
    out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
  }
  return true;
}

// Exact wire-identical canonical auth payload matching python/pal_shell_worker/protocol.py::auth_message:
// ["pal-shell-auth-v1","<nonce>","<worker_id>","<epoch>","<client_id>"]
inline std::optional<std::string> canonical_auth_message(std::string_view nonce, std::string_view worker_id, std::string_view epoch,
                                                         std::string_view client_id) {
  auto e_nonce = service::common_worker::crypto::encode_json_string(nonce);
  auto e_worker = service::common_worker::crypto::encode_json_string(worker_id);
  auto e_epoch = service::common_worker::crypto::encode_json_string(epoch);
  auto e_client = service::common_worker::crypto::encode_json_string(client_id);
  if(!e_nonce || !e_worker || !e_epoch || !e_client) return std::nullopt;
  std::string out;
  out.reserve(e_nonce->size() + e_worker->size() + e_epoch->size() + e_client->size() + 32);
  out.append("[\"pal-shell-auth-v1\",");
  out.append(*e_nonce);
  out.push_back(',');
  out.append(*e_worker);
  out.push_back(',');
  out.append(*e_epoch);
  out.push_back(',');
  out.append(*e_client);
  out.push_back(']');
  return out;
}

using KeyBytes = std::array<std::uint8_t, 32>;
struct KeyPair {
  KeyBytes private_key{};
  KeyBytes public_key{};
};

#ifdef PAL_SHELL_HAS_OPENSSL
struct EvpPkeyDeleter {
  void operator()(EVP_PKEY* p) const noexcept {
    if(p) EVP_PKEY_free(p);
  }
};
struct EvpPkeyCtxDeleter {
  void operator()(EVP_PKEY_CTX* p) const noexcept {
    if(p) EVP_PKEY_CTX_free(p);
  }
};
struct EvpMdCtxDeleter {
  void operator()(EVP_MD_CTX* p) const noexcept {
    if(p) EVP_MD_CTX_free(p);
  }
};

inline std::optional<std::string> random_nonce_hex() {
  std::array<std::uint8_t, 32> buf{};
  if(RAND_bytes(buf.data(), static_cast<int>(buf.size())) != 1) return std::nullopt;
  return to_hex(buf.data(), buf.size());
}

inline std::optional<KeyPair> ed25519_generate_keypair() noexcept {
  std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter> ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr));
  if(!ctx || EVP_PKEY_keygen_init(ctx.get()) != 1) return std::nullopt;
  EVP_PKEY* raw = nullptr;
  if(EVP_PKEY_keygen(ctx.get(), &raw) != 1 || !raw) return std::nullopt;
  std::unique_ptr<EVP_PKEY, EvpPkeyDeleter> key(raw);
  KeyPair out{};
  std::size_t priv_len = out.private_key.size();
  std::size_t pub_len = out.public_key.size();
  if(EVP_PKEY_get_raw_private_key(key.get(), out.private_key.data(), &priv_len) != 1 || priv_len != 32 ||
     EVP_PKEY_get_raw_public_key(key.get(), out.public_key.data(), &pub_len) != 1 || pub_len != 32) {
    return std::nullopt;
  }
  return out;
}

inline std::optional<std::string> ed25519_sign_hex(KeyBytes priv32, std::string_view message) {
  std::unique_ptr<EVP_PKEY, EvpPkeyDeleter> key(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, priv32.data(), priv32.size()));
  if(!key) return std::nullopt;
  std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter> md(EVP_MD_CTX_new());
  if(!md || EVP_DigestSignInit(md.get(), nullptr, nullptr, nullptr, key.get()) != 1) return std::nullopt;
  std::array<std::uint8_t, 64> sig{};
  std::size_t sig_len = sig.size();
  if(EVP_DigestSign(md.get(), sig.data(), &sig_len, reinterpret_cast<unsigned char const*>(message.data()), message.size()) != 1 || sig_len != 64) {
    return std::nullopt;
  }
  return to_hex(sig.data(), sig.size());
}

inline bool ed25519_verify_hex(KeyBytes pub32, std::string_view message, std::string_view sig_hex) noexcept {
  std::array<std::uint8_t, 64> sig{};
  if(!from_hex(sig_hex, sig.data(), sig.size())) return false;
  std::unique_ptr<EVP_PKEY, EvpPkeyDeleter> key(EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, pub32.data(), pub32.size()));
  if(!key) return false;
  std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter> md(EVP_MD_CTX_new());
  if(!md || EVP_DigestVerifyInit(md.get(), nullptr, nullptr, nullptr, key.get()) != 1) return false;
  return EVP_DigestVerify(md.get(), sig.data(), sig.size(), reinterpret_cast<unsigned char const*>(message.data()), message.size()) == 1;
}
#endif

#ifndef _WIN32
// Enforces owner-private regular non-symlink key file (0600), matching client.py::load_private_key.
inline std::optional<KeyBytes> load_private_key_file(std::string path) noexcept {
  if(path.empty()) return std::nullopt;
  struct stat lst{};
  if(::lstat(path.c_str(), &lst) != 0) return std::nullopt;
  if(!S_ISREG(lst.st_mode) || lst.st_uid != ::getuid() || (lst.st_mode & 0077) != 0) return std::nullopt;
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if(fd < 0) return std::nullopt;
  struct stat fst{};
  bool ok = (::fstat(fd, &fst) == 0 && S_ISREG(fst.st_mode) && fst.st_uid == ::getuid() && (fst.st_mode & 0077) == 0);
  char buf[128]{};
  ssize_t n = ok ? ::read(fd, buf, sizeof(buf) - 1) : -1;
  ::close(fd);
  if(!ok || n < 64) return std::nullopt;
  std::string_view sv(buf, static_cast<std::size_t>(n));
  while(!sv.empty() && (sv.back() == '\n' || sv.back() == '\r' || sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
  while(!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
  KeyBytes out{};
  if(!from_hex(sv, out.data(), out.size())) return std::nullopt;
  return out;
}
#endif
} // namespace pal::shell::contract::auth_wire

namespace shell_auth = pal::shell::contract::auth_wire;
namespace shell_aw = portal::wire;
#define SHELL_HELLO_FIELDS(X, T) X(T, 1, protocol_version, shell_aw::u32)
PORTAL_WIRE_RECORD(shell_auth::HelloWire, 0x5201, 1, SHELL_HELLO_FIELDS);
#define SHELL_HELLO_REPLY_FIELDS(X, T)                                                                                                                         \
  X(T, 1, protocol_version, shell_aw::u32) X(T, 2, worker_id, shell_aw::blob<256>) X(T, 3, epoch, shell_aw::blob<64>) X(T, 4, nonce, shell_aw::blob<128>)
PORTAL_WIRE_RECORD(shell_auth::HelloReplyWire, 0x5202, 1, SHELL_HELLO_REPLY_FIELDS);
#define SHELL_AUTH_FIELDS(X, T) X(T, 1, client_id, shell_aw::blob<256>) X(T, 2, signature_hex, shell_aw::blob<256>)
PORTAL_WIRE_RECORD(shell_auth::AuthWire, 0x5203, 1, SHELL_AUTH_FIELDS);
#define SHELL_AUTH_REPLY_FIELDS(X, T)                                                                                                                          \
  X(T, 1, ok, shell_aw::boolean) X(T, 2, failure, shell_aw::maybe<shell_aw::record<pal::shell::contract::wire_projection::FailureWire>>)
PORTAL_WIRE_RECORD(shell_auth::AuthReplyWire, 0x5204, 1, SHELL_AUTH_REPLY_FIELDS);
#define SHELL_BOUNDARY_FIELDS(X, T) X(T, 1, method, shell_aw::blob<128>) X(T, 2, payload, shell_aw::blob<786432>)
PORTAL_WIRE_RECORD(shell_auth::BoundaryWire, 0x5205, 1, SHELL_BOUNDARY_FIELDS);
#define SHELL_BOUNDARY_REPLY_FIELDS(X, T)                                                                                                                      \
  X(T, 1, payload, shell_aw::blob<786432>) X(T, 2, failure, shell_aw::maybe<shell_aw::record<pal::shell::contract::wire_projection::FailureWire>>)
PORTAL_WIRE_RECORD(shell_auth::BoundaryReplyWire, 0x5206, 1, SHELL_BOUNDARY_REPLY_FIELDS);
#undef SHELL_HELLO_FIELDS
#undef SHELL_HELLO_REPLY_FIELDS
#undef SHELL_AUTH_FIELDS
#undef SHELL_AUTH_REPLY_FIELDS

namespace pal::shell::contract::auth_wire {
using ConsumeGrant = rpc::signature_method<0x204, 1, BoundaryReplyWire(BoundaryWire)>;
using BoundaryCall = rpc::signature_method<0x203, 1, BoundaryReplyWire(BoundaryWire)>;
using Hello = rpc::signature_method<0x201, 1, HelloReplyWire(HelloWire)>;
using Authenticate = rpc::signature_method<0x202, 1, AuthReplyWire(AuthWire)>;
} // namespace pal::shell::contract::auth_wire
