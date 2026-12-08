#pragma once
#include "native/domain/common_worker.hpp"
#include "native/service/operation_index.hpp"
#include "native/service/output_reservations.hpp"
#include "native/service/worker_events.hpp"
#include "native/service/worker_outputs.hpp"
#include <array>
#include <cstdint>
#include <cstring>
#include <lease/lease.hpp>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pal::shell::service::common_worker {
using Id = std::uint64_t;

namespace crypto {
inline std::array<std::uint8_t, 32> sha256(std::string_view input) noexcept {
  static constexpr std::uint32_t k[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu,
      0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau,
      0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u,
      0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
      0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
      0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  std::uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  auto rotr = [](std::uint32_t x, unsigned n) noexcept -> std::uint32_t { return (x >> n) | (x << (32u - n)); };
  auto compress = [&](std::uint8_t const* block) noexcept {
    std::uint32_t w[64];
    for(unsigned i = 0; i < 16; ++i) {
      w[i] = (std::uint32_t(block[i * 4]) << 24) | (std::uint32_t(block[i * 4 + 1]) << 16) | (std::uint32_t(block[i * 4 + 2]) << 8) |
             std::uint32_t(block[i * 4 + 3]);
    }
    for(unsigned i = 16; i < 64; ++i) {
      const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for(unsigned i = 0; i < 64; ++i) {
      const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const std::uint32_t ch = (e & f) ^ ((~e) & g);
      const std::uint32_t t1 = hh + S1 + ch + k[i] + w[i];
      const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t t2 = S0 + maj;
      hh = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  };
  const auto* ptr = reinterpret_cast<std::uint8_t const*>(input.data());
  std::size_t rem = input.size();
  while(rem >= 64) {
    compress(ptr);
    ptr += 64;
    rem -= 64;
  }
  std::uint8_t tail[128]{};
  if(rem) std::memcpy(tail, ptr, rem);
  tail[rem] = 0x80u;
  const std::size_t pad_len = rem < 56 ? 64 : 128;
  const std::uint64_t bit_len = static_cast<std::uint64_t>(input.size()) * 8u;
  for(unsigned i = 0; i < 8; ++i) tail[pad_len - 8 + i] = static_cast<std::uint8_t>(bit_len >> ((7 - i) * 8));
  compress(tail);
  if(pad_len == 128) compress(tail + 64);
  std::array<std::uint8_t, 32> out{};
  for(unsigned i = 0; i < 8; ++i) {
    out[i * 4] = static_cast<std::uint8_t>(h[i] >> 24);
    out[i * 4 + 1] = static_cast<std::uint8_t>(h[i] >> 16);
    out[i * 4 + 2] = static_cast<std::uint8_t>(h[i] >> 8);
    out[i * 4 + 3] = static_cast<std::uint8_t>(h[i]);
  }
  return out;
}

inline std::array<std::uint8_t, 32> hmac_sha256(std::string_view key, std::string_view data) {
  std::array<std::uint8_t, 64> block{};
  if(key.size() > 64) {
    const auto digest = sha256(key);
    std::memcpy(block.data(), digest.data(), 32);
  } else if(!key.empty()) {
    std::memcpy(block.data(), key.data(), key.size());
  }
  std::string inner;
  inner.resize(64 + data.size());
  for(unsigned i = 0; i < 64; ++i) inner[i] = static_cast<char>(block[i] ^ 0x36u);
  if(!data.empty()) std::memcpy(inner.data() + 64, data.data(), data.size());
  const auto inner_hash = sha256(inner);
  std::string outer;
  outer.resize(96);
  for(unsigned i = 0; i < 64; ++i) outer[i] = static_cast<char>(block[i] ^ 0x5cu);
  std::memcpy(outer.data() + 64, inner_hash.data(), 32);
  return sha256(outer);
}

inline bool constant_time_equal(std::uint8_t const* a, std::uint8_t const* b, std::size_t n) noexcept {
  std::uint8_t diff = 0;
  for(std::size_t i = 0; i < n; ++i) diff |= static_cast<std::uint8_t>(a[i] ^ b[i]);
  return diff == 0;
}

inline std::string base64url_encode(std::string_view input) {
  static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  out.reserve(((input.size() + 2) / 3) * 4);
  const auto* p = reinterpret_cast<std::uint8_t const*>(input.data());
  std::size_t i = 0;
  while(i + 3 <= input.size()) {
    const std::uint32_t v = (std::uint32_t(p[i]) << 16) | (std::uint32_t(p[i + 1]) << 8) | std::uint32_t(p[i + 2]);
    out.push_back(alphabet[(v >> 18) & 63u]);
    out.push_back(alphabet[(v >> 12) & 63u]);
    out.push_back(alphabet[(v >> 6) & 63u]);
    out.push_back(alphabet[v & 63u]);
    i += 3;
  }
  const std::size_t rem = input.size() - i;
  if(rem == 1) {
    const std::uint32_t v = std::uint32_t(p[i]) << 16;
    out.push_back(alphabet[(v >> 18) & 63u]);
    out.push_back(alphabet[(v >> 12) & 63u]);
    out.push_back('=');
    out.push_back('=');
  } else if(rem == 2) {
    const std::uint32_t v = (std::uint32_t(p[i]) << 16) | (std::uint32_t(p[i + 1]) << 8);
    out.push_back(alphabet[(v >> 18) & 63u]);
    out.push_back(alphabet[(v >> 12) & 63u]);
    out.push_back(alphabet[(v >> 6) & 63u]);
    out.push_back('=');
  }
  return out;
}

inline std::optional<std::string> base64url_decode(std::string_view input) {
  if(input.empty() || (input.size() % 4) != 0) return std::nullopt;
  auto val = [](unsigned char c) noexcept -> int {
    if(c >= 'A' && c <= 'Z') return c - 'A';
    if(c >= 'a' && c <= 'z') return c - 'a' + 26;
    if(c >= '0' && c <= '9') return c - '0' + 52;
    if(c == '-' || c == '+') return 62;
    if(c == '_' || c == '/') return 63;
    return -1;
  };
  std::string out;
  out.reserve((input.size() / 4) * 3);
  for(std::size_t i = 0; i < input.size(); i += 4) {
    const bool last = (i + 4 == input.size());
    const int a = val(static_cast<unsigned char>(input[i]));
    const int b = val(static_cast<unsigned char>(input[i + 1]));
    if(a < 0 || b < 0) return std::nullopt;
    const bool pad2 = (input[i + 2] == '=');
    const bool pad3 = (input[i + 3] == '=');
    if((pad2 || pad3) && !last) return std::nullopt;
    if(pad2 && !pad3) return std::nullopt;
    const int c = pad2 ? 0 : val(static_cast<unsigned char>(input[i + 2]));
    const int d = pad3 ? 0 : val(static_cast<unsigned char>(input[i + 3]));
    if(c < 0 || d < 0) return std::nullopt;
    const std::uint32_t v = (std::uint32_t(a) << 18) | (std::uint32_t(b) << 12) | (std::uint32_t(c) << 6) | std::uint32_t(d);
    out.push_back(static_cast<char>((v >> 16) & 0xffu));
    if(!pad2) out.push_back(static_cast<char>((v >> 8) & 0xffu));
    if(!pad3) out.push_back(static_cast<char>(v & 0xffu));
  }
  return out;
}

inline std::optional<std::string> encode_json_string(std::string_view value) {
  std::string out;
  out.reserve(value.size() + 2);
  out.push_back('"');
  for(unsigned char ch : value) {
    if(ch == '"' || ch == '\\') {
      out.push_back('\\');
      out.push_back(static_cast<char>(ch));
    } else if(ch < 0x20u) {
      return std::nullopt; // Tokens and epochs never contain control bytes.
    } else {
      out.push_back(static_cast<char>(ch));
    }
  }
  out.push_back('"');
  return out;
}

struct ParsedJsonString {
  std::string value;
  std::size_t next = 0;
};

struct ParsedJsonU64 {
  Id value = 0;
  std::size_t next = 0;
};

inline std::optional<ParsedJsonString> parse_json_string(std::string_view input, std::size_t pos) {
  if(pos >= input.size() || input[pos] != '"') return std::nullopt;
  ++pos;
  std::string out;
  while(pos < input.size()) {
    char ch = input[pos++];
    if(ch == '"') return ParsedJsonString{std::move(out), pos};
    if(ch == '\\') {
      if(pos >= input.size()) return std::nullopt;
      char esc = input[pos++];
      if(esc == '"' || esc == '\\' || esc == '/') out.push_back(esc);
      else return std::nullopt;
    } else if(static_cast<unsigned char>(ch) < 0x20u) {
      return std::nullopt;
    } else {
      out.push_back(ch);
    }
  }
  return std::nullopt;
}

inline std::optional<ParsedJsonU64> parse_json_u64(std::string_view input, std::size_t pos) {
  if(pos >= input.size()) return std::nullopt;
  char first = input[pos];
  if(first < '0' || first > '9') return std::nullopt;
  if(first == '0') {
    ++pos;
    if(pos < input.size() && input[pos] >= '0' && input[pos] <= '9') return std::nullopt;
    return ParsedJsonU64{0, pos};
  }
  Id value = 0;
  while(pos < input.size() && input[pos] >= '0' && input[pos] <= '9') {
    const Id digit = static_cast<Id>(input[pos] - '0');
    if(value > (std::numeric_limits<Id>::max() - digit) / 10u) return std::nullopt;
    value = value * 10u + digit;
    ++pos;
  }
  return ParsedJsonU64{value, pos};
}
} // namespace crypto

struct SnapshotProof {
  bool ok = false;
  std::string token;
  Id stdout_total = 0;
  Id stderr_total = 0;
};

struct ValidationOutcome {
  bool ok = true;
  std::string code;
  std::string message;
};

struct SubmitCheck {
  std::string cmd;
  std::string cwd;
  bool tty = false;
  bool has_stdin = false;
  std::size_t stdin_size = 0;
  bool has_wait = false;
  std::int64_t wait_ms = 0;
  bool has_timeout = false;
  std::int64_t timeout_ms = 0;
  bool stdin_supported = true;
  bool is_windows = false;
};

struct SessionCheck {
  std::int64_t session_id = 0;
  std::string action;
  bool has_wait = false;
  std::int64_t wait_ms = 0;
  bool has_extend = false;
  std::int64_t extend_by_ms = 0;
  bool has_rows = false;
  std::int64_t rows = 0;
  bool has_columns = false;
  std::int64_t columns = 0;
  bool privileged_owner = false;
  bool session_known = false;
};

inline ValidationOutcome validate_submit(SubmitCheck input) {
  if(input.cmd.empty() || input.cmd.size() > 262144 || input.cmd.find('\0') != std::string::npos) {
    return {false, "invalid_request", "cmd must be a non-empty string without NUL bytes"};
  }
  if(input.cwd.size() > 262144 || input.cwd.find('\0') != std::string::npos) { return {false, "invalid_request", "cwd must be a string without NUL bytes"}; }
  if(input.has_stdin) {
    if(input.stdin_size > 1048576) return {false, "invalid_stdin", "stdin exceeds 1048576 bytes"};
    if(input.tty) return {false, "stdin_pty_conflict", "stdin requires tty=false"};
    if(!input.stdin_supported) return {false, "stdin_unsupported", "Update the worker native extension to support stdin"};
  }
  if(input.is_windows && input.tty) { return {false, "pty_unsupported", "Windows prototype does not provide interactive ConPTY"}; }
  const std::int64_t effective_wait = input.has_wait ? input.wait_ms : (input.tty ? 1000 : 300000);
  if(effective_wait < 0 || effective_wait > 300000) { return {false, "invalid_request", "wait_ms must be between 0 and 300000"}; }
  const std::int64_t effective_timeout = input.has_timeout ? input.timeout_ms : 0;
  if(effective_timeout < 0 || effective_timeout > 2147483647LL) { return {false, "invalid_request", "timeout_ms out of range"}; }
  return {true, {}, {}};
}

inline ValidationOutcome validate_session(SessionCheck input) {
  if(input.session_id < 1) return {false, "invalid_request", "session_id out of range"};
  if(!input.session_known) return {false, "invalid_session", "Session is unknown or released"};
  if(input.action != "read" && input.action != "write" && input.action != "resize" && input.action != "terminate" && input.action != "watch" &&
     input.action != "extend" && input.action != "unwatch") {
    return {false, "invalid_request", "Unsupported session action or arguments"};
  }
  if(input.action == "watch" || input.action == "extend") {
    const std::int64_t min_delta = input.action == "extend" ? 1 : 0;
    const std::int64_t delta = input.has_extend ? input.extend_by_ms : 0;
    if(delta < min_delta || delta > 2147483647LL) { return {false, "invalid_request", "extend_by_ms out of range"}; }
    if(input.action == "watch") {
      if(!input.has_wait || input.wait_ms < 1 || input.wait_ms > 300000) { return {false, "invalid_request", "wait_ms must be between 1 and 300000"}; }
    }
    if(delta > 0 && input.privileged_owner) { return {false, "deadline_not_extendable", "Signed management budgets cannot be extended"}; }
  } else if(input.action == "read") {
    const std::int64_t w = input.has_wait ? input.wait_ms : 0;
    if(w < 0 || w > 300000) return {false, "invalid_request", "wait_ms must be between 0 and 300000"};
  } else if(input.action == "resize") {
    if(!input.has_rows || input.rows < 1 || input.rows > 65535 || !input.has_columns || input.columns < 1 || input.columns > 65535) {
      return {false, "invalid_request", "rows and columns must be between 1 and 65535"};
    }
  }
  return {true, {}, {}};
}

// Unified native CommonWorker kernel owning lifecycle, snapshot proof crypto,
// monotonic request allocation, and shared domain validation via Lease + Jacquard.
struct IndexReply {
  bool valid = true;
  Id number = 0, aux = 0;
  std::string text;
};
class Service {
  struct State {
    domain::CommonWorkerLifecycle lifecycle{};
    std::string epoch;
    std::string snapshot_key;
    Id next_request = 1;
    Id output_limit = 0;
    Id retained_limit = 0;
    OperationIndex operations;
    WorkerOutputs outputs;
    WorkerEvents events;
    OutputReservations reservations;
    std::set<std::string, std::less<>> helper_reservations;

    State(std::string ep, std::string key, Id out_lim, Id ret_lim, Id op_lim)
        : epoch(std::move(ep)), snapshot_key(std::move(key)), output_limit(out_lim), retained_limit(ret_lim), operations(op_lim), outputs(), events(0),
          reservations(out_lim, ret_lim) {}
  };

  std::unique_ptr<State> state_;
  lease::access::exclusive_access<State> owner_;

public:
  Service(std::string epoch, std::string snapshot_key, Id output_limit, Id retained_limit, Id operation_limit)
      : state_(std::make_unique<State>(std::move(epoch), std::move(snapshot_key), output_limit, retained_limit, operation_limit)),
        owner_(lease::access::make_rw(*state_)) {}

  Service(Service const&) = delete;
  Service& operator=(Service const&) = delete;

  bool draining() const noexcept {
    return owner_.borrow_ro().read([](State const& s) noexcept { return s.lifecycle.draining(); });
  }

  bool closed() const noexcept {
    return owner_.borrow_ro().read([](State const& s) noexcept { return s.lifecycle.closing_or_closed(); });
  }

  bool fully_closed() const noexcept {
    return owner_.borrow_ro().read([](State const& s) noexcept { return s.lifecycle.closed(); });
  }

  std::uint32_t active_ops() const noexcept {
    return owner_.borrow_ro().read([](State const& s) noexcept { return s.lifecycle.active_ops(); });
  }

  bool set_draining(bool value) noexcept {
    return owner_.write([value](State& s) noexcept {
      if(s.lifecycle.closing_or_closed()) return false;
      if(value) return s.lifecycle.draining() ? true : s.lifecycle.begin_drain();
      return s.lifecycle.open() ? true : s.lifecycle.resume_open();
    });
  }

  bool admit_active_op() noexcept {
    return owner_.write([](State& s) noexcept { return s.lifecycle.admit_op(); });
  }

  bool settle_active_op() noexcept {
    return owner_.write([](State& s) noexcept { return s.lifecycle.settle_op(); });
  }

  bool begin_close() noexcept {
    return owner_.write([](State& s) noexcept {
      if(s.lifecycle.closing_or_closed()) return true;
      return s.lifecycle.begin_close();
    });
  }

  bool finish_close() noexcept {
    return owner_.write([](State& s) noexcept {
      if(s.lifecycle.closed()) return true;
      return s.lifecycle.finish_close();
    });
  }

  Id next_request_id() noexcept {
    return owner_.write([](State& s) noexcept {
      if(s.next_request == std::numeric_limits<Id>::max()) return Id{0};
      return s.next_request++;
    });
  }

  std::string output_token(Id id) const {
    return owner_.borrow_ro().read([&](State const& s) {
      const auto digest = crypto::hmac_sha256(s.snapshot_key, s.epoch + ":output:" + std::to_string(id));
      return std::string("n:") + crypto::base64url_encode(std::string_view(reinterpret_cast<char const*>(digest.data()), digest.size()));
    });
  }
  std::string sign_snapshot(std::string token, Id stdout_total, Id stderr_total) const {
    return owner_.borrow_ro().read([&](State const& s) -> std::string {
      auto encoded_token = crypto::encode_json_string(token);
      auto encoded_epoch = crypto::encode_json_string(s.epoch);
      if(!encoded_token || !encoded_epoch) return {};
      std::string raw;
      raw.reserve(encoded_token->size() + encoded_epoch->size() + 48);
      raw.push_back('[');
      raw.append(*encoded_token);
      raw.push_back(',');
      raw.append(std::to_string(stdout_total));
      raw.push_back(',');
      raw.append(std::to_string(stderr_total));
      raw.push_back(',');
      raw.append(*encoded_epoch);
      raw.push_back(']');
      const auto sig = crypto::hmac_sha256(s.snapshot_key, raw);
      std::string payload;
      payload.reserve(32 + raw.size());
      payload.append(reinterpret_cast<char const*>(sig.data()), 32);
      payload.append(raw);
      return crypto::base64url_encode(payload);
    });
  }

  SnapshotProof verify_snapshot(std::string snapshot_b64) const {
    return owner_.borrow_ro().read([&](State const& s) -> SnapshotProof {
      auto decoded = crypto::base64url_decode(snapshot_b64);
      if(!decoded || decoded->size() < 34) return {};
      const auto* tag = reinterpret_cast<std::uint8_t const*>(decoded->data());
      std::string_view raw(decoded->data() + 32, decoded->size() - 32);
      const auto expected = crypto::hmac_sha256(s.snapshot_key, raw);
      if(!crypto::constant_time_equal(tag, expected.data(), 32)) return {};
      if(raw.empty() || raw[0] != '[') return {};
      auto tok = crypto::parse_json_string(raw, 1);
      if(!tok || tok->next >= raw.size() || raw[tok->next] != ',') return {};
      auto out_n = crypto::parse_json_u64(raw, tok->next + 1);
      if(!out_n || out_n->next >= raw.size() || raw[out_n->next] != ',') return {};
      auto err_n = crypto::parse_json_u64(raw, out_n->next + 1);
      if(!err_n || err_n->next >= raw.size() || raw[err_n->next] != ',') return {};
      auto ep = crypto::parse_json_string(raw, err_n->next + 1);
      if(!ep || ep->next + 1 != raw.size() || raw[ep->next] != ']') return {};
      if(ep->value != s.epoch) return {};
      return SnapshotProof{true, std::move(tok->value), out_n->value, err_n->value};
    });
  }

  // Standalone C++ unified worker operations (used by C++ service callers & tests).
  int admit_operation(std::string oid, std::string fingerprint) {
    return owner_.write([&](State& s) {
      if(!s.lifecycle.open() && !s.operations.generation(oid)) return -1;
      return static_cast<int>(s.operations.admit(std::move(oid), std::move(fingerprint)));
    });
  }
  void settle_operation(std::string operation, bool failed) {
    owner_.write([&](State& s) {
      const auto generation = s.operations.generation(operation);
      if(generation) (void)s.operations.settle(operation, generation, "null", "null", failed);
    });
  }

  bool reserve_output(std::string oid) {
    return owner_.write([&](State& s) {
      if(s.reservations.contains(oid)) return true;
      if(!s.reservations.valid() || s.reservations.count() + s.helper_reservations.size() >= s.retained_limit / s.output_limit) return false;
      const auto rc = s.reservations.reserve(std::move(oid));
      return rc == OutputReservations::Admission::reserved || rc == OutputReservations::Admission::existing;
    });
  }

  void discard_reservation(std::string oid) {
    owner_.write([&](State& s) { (void)s.reservations.release(oid); });
  }

  Id reserved_bytes() const noexcept {
    return owner_.borrow_ro().read([](State const& s) noexcept { return s.reservations.reserved_bytes() + s.helper_reservations.size() * s.output_limit; });
  }

  bool reservation_available() const noexcept {
    return owner_.borrow_ro().read([](State const& s) noexcept {
      return s.reservations.valid() && s.reservations.count() + s.helper_reservations.size() < s.retained_limit / s.output_limit;
    });
  }

  // Owning value ABI for the cold file/approval facade. Ordinary and protected
  // operations share this exact identity index and generation authority.
  IndexReply index(unsigned action, std::string operation, Id generation, std::string first, std::string second, bool flag) {
    return owner_.write([&](State& s) -> IndexReply {
      switch(action) {
      case 0:
        return {true, s.operations.count()};
      case 1:
        return {true, s.operations.set_limit(generation)};
      case 2:
        return {true, static_cast<Id>(s.operations.admit(std::move(operation), std::move(first)))};
      case 3:
        return {true, s.operations.generation(operation)};
      case 4: {
        auto value = s.operations.fingerprint(operation, generation);
        return {value.has_value(), 0, 0, value ? std::string(*value) : std::string{}};
      }
      case 5: {
        auto value = s.operations.state(operation, generation);
        return {value.has_value(), 0, 0, value ? std::string(*value) : std::string{}};
      }
      case 6: {
        auto value = s.operations.payload(operation, generation, flag);
        return {value.has_value(), 0, 0, value ? std::string(*value) : std::string{}};
      }
      case 7:
        return {true, s.operations.prepare(operation, generation)};
      case 8:
        return {true, s.operations.commit(operation, generation)};
      case 9:
        return {true, s.operations.settle(operation, generation, std::move(first), std::move(second), flag)};
      case 10:
        return {true, s.operations.replace_result(operation, generation, std::move(first))};
      case 11:
        return {true, s.operations.forget_unsubmitted(operation, generation)};
      default:
        return {false};
      }
    });
  }
  IndexReply helper_quota(unsigned action, std::string operation) {
    return owner_.write([&](State& s) -> IndexReply {
      const bool available = s.reservations.valid() && s.reservations.count() + s.helper_reservations.size() < s.retained_limit / s.output_limit;
      switch(action) {
      case 0:
        return {true, s.helper_reservations.size(), s.helper_reservations.size() * s.output_limit};
      case 1:
        return {true, available};
      case 2:
        if(s.helper_reservations.contains(operation)) return {true, 1};
        if(!available || s.lifecycle.closing_or_closed() || !s.operations.generation(operation)) return {true, 0};
        s.helper_reservations.insert(std::move(operation));
        return {true, 1};
      case 3:
        return {true, s.helper_reservations.erase(operation)};
      default:
        return {false};
      }
    });
  }

  std::string observe_output(Id native_id, contract::ProcessState status, std::string payload, std::string token) {
    return owner_.write([&](State& s) -> std::string {
      const auto oid = contract::LocalOutputId{native_id};
      const auto rc = s.outputs.observe(oid, status, std::move(payload), std::move(token));
      if(rc == WorkerOutputs::Observation::updated || rc == WorkerOutputs::Observation::preserved_terminal) { return std::string(s.outputs.token(oid)); }
      return {};
    });
  }

  std::string retire_output(std::string token) {
    return owner_.write([&](State& s) -> std::string {
      auto rec = s.outputs.get(token);
      if(!rec) return {};
      const auto nid = rec->native_id;
      auto op = s.outputs.retire(token);
      (void)s.events.discard(nid);
      if(!op.empty()) (void)s.reservations.release(op);
      return op;
    });
  }

  bool publish_event(Id native_id, contract::ProcessState status, bool watching, std::string payload, std::string execution) {
    return owner_.write([&](State& s) {
      const auto rc = s.events.publish(contract::LocalOutputId{native_id}, status, watching, std::move(payload), std::move(execution));
      return rc == WorkerEvents::Publication::retained || rc == WorkerEvents::Publication::removed;
    });
  }

  std::vector<WorkerEvents::Record> events_page(Id after, Id limit) const {
    return owner_.borrow_ro().read([&](State const& s) { return s.events.page(contract::WorkerEventCursor{after}, limit); });
  }
  void discard_event(Id id) {
    owner_.write([&](State& s) { (void)s.events.discard(contract::LocalOutputId{id}); });
  }
};
} // namespace pal::shell::service::common_worker
