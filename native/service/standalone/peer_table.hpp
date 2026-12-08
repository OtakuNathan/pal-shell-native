#pragma once
#ifndef _WIN32
#include "native/domain/wire_dfa.hpp"
#include "native/service/standalone/types.hpp"
#include <cstdint>
#include <lease/lease.hpp>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pal::shell::service::standalone_worker {

struct PeerCallbacks {
  void* target = nullptr;
  void (*on_frame)(void*, std::uint64_t, channel_io::Frame) = nullptr;
  void (*on_closed)(void*, std::uint64_t) noexcept = nullptr;
};

// Owns per-connection framing, Jacquard WireDfa authentication state, and
// Channel lifetime across multiplexed worker peers.
class PeerTable final {
  struct PeerState {
    domain::WireDfa dfa{domain::WireDfa::default_max_frame};
    std::string nonce;
    std::string client;
    bool bound = false;
    bool closed = false;
    std::vector<channel_io::Bytes> deferred;
  };
  struct Peer {
    PeerCallbacks callbacks;
    std::uint64_t id;
    PeerState state;
    lease::access::exclusive_access<PeerState> owner;
    std::unique_ptr<channel_io::Channel> channel;
    Peer(PeerCallbacks cb, std::uint64_t peer_id) : callbacks(cb), id(peer_id), owner(lease::access::make_rw(state)) {}

    void send(channel_io::Bytes framed) {
      if(channel && channel->open()) {
        (void)channel->send(std::move(framed));
        return;
      }
      owner.write([&](PeerState& s) {
        if(!s.bound) s.deferred.push_back(std::move(framed));
      });
    }
  };

  std::map<std::uint64_t, std::unique_ptr<Peer>> peers_;
  std::uint64_t next_peer_ = 1;

  static void on_frame_trampoline(void* target, channel_io::Frame frame) {
    auto* peer = static_cast<Peer*>(target);
    if(peer->callbacks.on_frame) peer->callbacks.on_frame(peer->callbacks.target, peer->id, std::move(frame));
  }
  static void on_closed_trampoline(void* target, int) noexcept {
    auto* peer = static_cast<Peer*>(target);
    if(peer->callbacks.on_closed) peer->callbacks.on_closed(peer->callbacks.target, peer->id);
  }

public:
  PeerTable() = default;
  PeerTable(PeerTable const&) = delete;
  PeerTable& operator=(PeerTable const&) = delete;

  template <class HasPendingAuth>
  std::optional<std::uint64_t> attach(uv_loop_t* loop, flux_foundry::uv_executor* executor, int fd, bool authenticated, PeerCallbacks cb,
                                      HasPendingAuth&& has_pending_auth) {
    std::erase_if(peers_, [&](auto const& item) { return item.second->channel && item.second->channel->joined() && !has_pending_auth(item.first); });
    if(peers_.size() >= 16 || next_peer_ == std::numeric_limits<std::uint64_t>::max()) return std::nullopt;
    const auto id = next_peer_++;
    auto peer = std::make_unique<Peer>(cb, id);
    if(authenticated) {
      peer->owner.write([](PeerState& p) {
        (void)p.dfa.on_hello(1);
        (void)p.dfa.on_auth(true, 1);
      });
    }
    auto* route = peer.get();
    peers_.emplace(id, std::move(peer));
    route->channel = std::make_unique<channel_io::Channel>(loop, executor, fd,
                                                           channel_io::ChannelRoute{route, &PeerTable::on_frame_trampoline, &PeerTable::on_closed_trampoline});
    auto flush = route->owner.write([](PeerState& p) {
      p.bound = true;
      return std::pair{std::exchange(p.deferred, {}), p.dfa.rejected()};
    });
    for(auto& frame : flush.first)
      if(route->channel->open()) (void)route->channel->send(std::move(frame));
    if(flush.second) route->channel->stop();
    if(!route->channel->open()) return std::nullopt;
    return id;
  }

  bool contains(std::uint64_t peer_id) const noexcept { return peers_.contains(peer_id); }

  void send(std::uint64_t peer_id, channel_io::Bytes framed) {
    auto found = peers_.find(peer_id);
    if(found != peers_.end()) found->second->send(std::move(framed));
  }

  bool reject(std::uint64_t peer_id) {
    auto found = peers_.find(peer_id);
    if(found == peers_.end()) return false;
    found->second->owner.write([](PeerState& p) noexcept { p.dfa.reject(); });
    if(found->second->channel) found->second->channel->stop();
    return true;
  }

  std::optional<domain::WireDfa::State> stage(std::uint64_t peer_id) const {
    auto found = peers_.find(peer_id);
    if(found == peers_.end()) return std::nullopt;
    return found->second->owner.borrow_ro().read([](PeerState const& p) noexcept { return p.dfa.state(); });
  }

  std::string nonce(std::uint64_t peer_id) const {
    auto found = peers_.find(peer_id);
    if(found == peers_.end()) return {};
    return found->second->owner.borrow_ro().read([](PeerState const& p) { return p.nonce; });
  }

  bool accept_grant(std::uint64_t peer_id, std::size_t frame_bytes) {
    auto found = peers_.find(peer_id);
    if(found == peers_.end()) return false;
    return found->second->owner.write([=](PeerState& p) { return p.dfa.on_grant(frame_bytes); });
  }

  bool accept_hello(std::uint64_t peer_id, std::string nonce_value, std::size_t frame_bytes) {
    auto found = peers_.find(peer_id);
    if(found == peers_.end()) return false;
    return found->second->owner.write([&](PeerState& p) {
      p.nonce = std::move(nonce_value);
      return p.dfa.on_hello(frame_bytes);
    });
  }

  bool accept_auth(std::uint64_t peer_id, bool verified, std::string client_id, std::size_t frame_bytes) {
    auto found = peers_.find(peer_id);
    if(found == peers_.end()) return false;
    return found->second->owner.write([&](PeerState& p) {
      if(!p.dfa.on_auth(verified, frame_bytes) || !verified) return false;
      p.client = std::move(client_id);
      p.nonce.clear();
      return true;
    });
  }

  bool accept_request(std::uint64_t peer_id, std::uint64_t frame_id, std::size_t frame_bytes) {
    auto found = peers_.find(peer_id);
    if(found == peers_.end()) return false;
    return found->second->owner.write([=](PeerState& p) { return p.dfa.on_request(frame_id, frame_bytes); });
  }

  void mark_closed(std::uint64_t peer_id) noexcept {
    auto found = peers_.find(peer_id);
    if(found != peers_.end()) {
      found->second->owner.write([](PeerState& p) noexcept {
        p.closed = true;
        p.dfa.close();
      });
    }
  }

  bool is_closed_or_multiplexed(std::uint64_t peer_id) const noexcept {
    auto found = peers_.find(peer_id);
    if(found == peers_.end()) return true;
    return found->second->owner.borrow_ro().read([](PeerState const& p) noexcept { return p.closed || p.dfa.multiplexed(); });
  }

  bool has_open() const noexcept {
    for(auto const& [id, peer] : peers_)
      if(peer->channel && peer->channel->open()) return true;
    return false;
  }

  bool all_joined() const noexcept {
    for(auto const& [id, peer] : peers_)
      if(peer->channel && !peer->channel->joined()) return false;
    return true;
  }

  void stop_all() noexcept {
    for(auto& [id, peer] : peers_)
      if(peer->channel) peer->channel->stop();
  }

  void clear() noexcept { peers_.clear(); }

  bool dfa_rejected() const noexcept {
    for(auto const& [id, peer] : peers_)
      if(peer->owner.borrow_ro().read([](PeerState const& p) noexcept { return p.dfa.rejected(); })) return true;
    return false;
  }

  bool authenticated() const noexcept {
    for(auto const& [id, peer] : peers_)
      if(peer->owner.borrow_ro().read([](PeerState const& p) noexcept { return p.dfa.multiplexed(); })) return true;
    return false;
  }

  bool any_closed() const noexcept {
    for(auto const& [id, peer] : peers_)
      if(peer->owner.borrow_ro().read([](PeerState const& p) noexcept { return p.closed; })) return true;
    return false;
  }
};
} // namespace pal::shell::service::standalone_worker
#endif
