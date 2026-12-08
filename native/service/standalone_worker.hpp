#pragma once
#ifndef _WIN32
#include "native/service/standalone/peer_table.hpp"
#include "native/service/standalone/read_waiter.hpp"
#include "native/service/standalone/types.hpp"
#include <array>
#include <cstdint>
#include <cstdlib>
#include <lease/lease.hpp>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace pal::shell::service::standalone_worker {

// Standalone C++ Common Shell Worker Service backed by the real native
// portal::pal_shell::Engine, speaking all 15 Portal Typed RPC methods from
// shell_service.def over FF/libuv Channel, gated by Jacquard WireDfa +
// CommonWorkerLifecycle and Lease exclusive ownership (-fno-exceptions).
class Worker final {
  struct State {
    std::string epoch;
    std::string shell_path = "/bin/bash";
    std::uint64_t output_limit = 8u * 1024u * 1024u;
    AuthPolicy auth_policy{};
    std::uint64_t next_engine_req = 1;
    std::map<std::uint64_t, PendingEngineCall> pending_calls;
    std::map<std::string, wire::QueryWire> completed_queries;
    std::map<std::string, std::uint64_t> pending_ops; // op_id -> engine_req_id
    std::map<std::uint64_t, SessionRecord> records;   // identity_id -> record
    std::map<std::uint64_t, std::uint64_t> session_to_record;
    std::map<std::uint64_t, std::uint64_t> output_to_record;
    std::map<std::string, std::uint64_t> op_to_record;
    std::map<std::string, std::uint64_t> token_to_record;
    std::uint64_t rejected_frames = 0;
    bool closing = false;
    bool stdin_supported = true;
    std::set<std::uint64_t> grants;
    std::uint64_t next_frame = 1;
    std::map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>> replies;
  };

  std::unique_ptr<State> state_;
  lease::access::exclusive_access<State> owner_;
  common_worker::Service core_;
  std::unique_ptr<portal::pal_shell::Engine> engine_;
  // Each peer owns authentication/framing only. The Engine, epoch, operation
  // journal, outputs and event cursor belong to this single Worker across peers.
  PeerTable peers_;
  uv_loop_t* loop_ = nullptr;
  flux_foundry::uv_executor* executor_ = nullptr;
  w::limits limits_{};
  BoundaryRoute boundary_{};
  ReadWaiter reads_;

  static void on_peer_frame(void* target, std::uint64_t peer_id, channel_io::Frame frame) {
    static_cast<Worker*>(target)->handle_peer_frame(peer_id, std::move(frame));
  }
  static void on_peer_closed(void* target, std::uint64_t peer_id) noexcept { static_cast<Worker*>(target)->handle_closed(peer_id); }
  static void on_wait_registered(void* target) noexcept { static_cast<Worker*>(target)->wake_reads(); }
  static void on_wait_finished(void* target, std::uint64_t id) noexcept { static_cast<Worker*>(target)->finish_read(id); }

  std::string sign_record_proof(bool measured, std::string token, std::uint64_t stdout_bytes, std::uint64_t stderr_bytes) const {
    return measured ? core_.sign_snapshot(std::move(token), stdout_bytes, stderr_bytes) : std::string{};
  }

  void send_frame(std::uint64_t request, w::bytes body) {
    auto route = owner_.write([&](State& s) -> std::optional<std::pair<std::uint64_t, std::uint64_t>> {
      auto found = s.replies.find(request);
      if(found == s.replies.end()) return std::nullopt;
      auto target = found->second;
      s.replies.erase(found);
      return target;
    });
    if(!route) return; // A disconnected caller cannot retire the operation.
    peers_.send(route->first, frame_envelope(route->second, std::move(body)));
  }

  template <class Method> void send_reply(std::uint64_t frame_id, typename Method::result_type reply) {
    w::bytes body;
    if(rpc::encode_response<Method>(body, reply, limits_) == rpc::errc::ok) send_frame(frame_id, std::move(body));
  }

  void send_rpc_error(std::uint64_t frame_id, rpc::envelope env, rpc::errc status) {
    w::bytes body;
    (void)rpc::error_reply(body, env, status, limits_);
    if(!body.empty()) send_frame(frame_id, std::move(body));
  }

  template <class Method> std::optional<typename Method::arguments> decode_request(rpc::envelope env) const {
    if(env.revision != Method::revision || env.fingerprint != Method::fingerprint()) return std::nullopt;
    typename Method::arguments out{};
    w::reader reader(env.payload, limits_);
    if(!Method::read_args(reader, out, std::make_index_sequence<Method::arity>{}) || !reader.empty()) return std::nullopt;
    return out;
  }

  void publish_snapshot_event(wire::SnapshotWire snapshot, bool watching) {
    w::bytes payload;
    const auto output_id = snapshot.output_id;
    const auto state = static_cast<contract::ProcessState>(snapshot.state);
    auto operation_id = snapshot.execution;
    if(w::encode_into<w::record<wire::SnapshotWire>>(std::move(snapshot), payload) != w::errc::ok) return;
    (void)core_.publish_event(output_id, state, watching, std::string(reinterpret_cast<char const*>(payload.data()), payload.size()), std::move(operation_id));
  }

  std::uint64_t next_engine_req_id() noexcept {
    return owner_.write([](State& s) noexcept { return s.next_engine_req++; });
  }
  int claim_operation(std::string operation, std::string fingerprint) {
    return static_cast<int>(core_.index(2, std::move(operation), 0, std::move(fingerprint), {}, false).number);
  }

  void reject_peer(std::uint64_t peer_id) {
    if(!peers_.contains(peer_id)) return;
    owner_.write([](State& s) noexcept { ++s.rejected_frames; });
    (void)peers_.reject(peer_id);
  }

  template <class Method> void peer_reply(std::uint64_t peer_id, std::uint64_t id, typename Method::result_type result) {
    if(!peers_.contains(peer_id)) return;
    w::bytes body;
    if(rpc::encode_response<Method>(body, result, limits_) != rpc::errc::ok) {
      reject_peer(peer_id);
      return;
    }
    peers_.send(peer_id, frame_envelope(id, std::move(body)));
  }

  void park_read(channel_io::Frame frame, std::string operation, std::uint64_t cursor, bool events, unsigned deadline, std::uint64_t auth_peer = 0) {
    if(reads_.park(std::move(frame), std::move(operation), cursor, events, deadline, auth_peer)) return;
    if(auth_peer) {
      reject_peer(auth_peer);
      return;
    }
  }

  void finish_read(std::uint64_t id) {
    auto wait = reads_.take(id);
    if(!wait) return;
    if(wait->auth_peer) {
      if(!peers_.is_closed_or_multiplexed(wait->auth_peer)) reject_peer(wait->auth_peer);
      return;
    }
    const bool active = owner_.borrow_ro().read([&](State const& s) noexcept { return !s.closing && s.replies.contains(id); });
    if(!active) return;
    rpc::envelope env{};
    if(rpc::read_envelope(w::view(wait->frame.body), rpc::request_magic, env, limits_) == rpc::errc::ok) {
      auto epoch = owner_.borrow_ro().read([](State const& s) { return s.epoch; });
      handle_frame(std::move(wait->frame), env, std::move(epoch), false);
    }
  }

  void wake_reads() {
    reads_.wake_if([&](std::uint64_t id, ReadWait const& read) {
      if(read.auth_peer) {
        return owner_.borrow_ro().read([](State const& s) noexcept { return s.closing; }) || peers_.is_closed_or_multiplexed(read.auth_peer);
      }
      return owner_.borrow_ro().read([&](State const& s) {
        return s.closing || !s.replies.contains(id) || (read.events ? !core_.events_page(read.cursor, 1).empty() : !s.pending_ops.contains(read.operation));
      });
    });
  }

  void handle_closed(std::uint64_t peer_id) noexcept {
    peers_.mark_closed(peer_id);
    owner_.write([&](State& s) {
      std::erase_if(s.replies, [&](auto const& entry) {
        if(entry.second.first != peer_id) return false;
        s.grants.erase(entry.first);
        return true;
      });
    });
    wake_reads();
  }

  // --- Engine event handlers ---

  void on_unsolicited_event(portal::pal_shell::Event ev) {
    owner_.write([&](State& s) {
      if(s.closing) return;
      auto it = s.session_to_record.find(ev.session);
      if(it == s.session_to_record.end()) return;
      auto& rec = s.records.at(it->second);
      rec.apply_event(lease::access::make_ro(ev));
      publish_snapshot_event(rec.to_snapshot(s.epoch, sign_record_proof(rec.measured, rec.token, rec.stdout_bytes, rec.stderr_bytes)), rec.observed.watching);
      (void)core_.observe_output(rec.output_id, static_cast<contract::ProcessState>(rec.state), "{}", rec.token);
    });
  }

  void on_submit_event(PendingEngineCall pending, portal::pal_shell::Event ev, bool engine_rejected) {
    wire::QueryWire reply{};
    const auto epoch = owner_.borrow_ro().read([](State const& s) { return s.epoch; });
    reply.identity = {epoch, pending.operation_id};
    if(engine_rejected) {
      core_.discard_reservation(pending.operation_id);
      reply.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      reply.failure = w::option<wire::FailureWire>{
          true, make_failure(contract::Extent::not_started, "rejected", ev.error.empty() ? "Engine rejected submission" : ev.error)};
      owner_.write([&](State& s) { s.completed_queries[pending.operation_id] = reply; });
      send_reply<wire::Submit>(pending.frame_id, std::move(reply));
      return;
    }
    reply = owner_.write([&](State& s) -> wire::QueryWire {
      const std::uint64_t sid = ev.session;
      const std::uint64_t oid = ev.output ? ev.output : ev.session;
      const std::uint64_t id_key = sid ? sid : oid;
      SessionRecord rec{};
      rec.session_id = sid;
      rec.output_id = oid;
      rec.identity_id = id_key;
      rec.operation_id = pending.operation_id;
      rec.token = core_.output_token(oid);
      rec.live_session = (sid != 0);
      rec.apply_event(lease::access::make_ro(ev));
      s.records[id_key] = rec;
      if(sid != 0) s.session_to_record[sid] = id_key;
      if(oid != 0) s.output_to_record[oid] = id_key;
      s.op_to_record[rec.operation_id] = id_key;
      s.token_to_record[rec.token] = id_key;
      (void)core_.observe_output(oid, static_cast<contract::ProcessState>(rec.state), "{}", rec.token);
      wire::QueryWire out{};
      out.identity = {s.epoch, rec.operation_id};
      out.state = static_cast<std::uint8_t>(wire::QueryState::complete);
      out.snapshot =
          w::option<wire::SnapshotWire>{true, rec.to_snapshot(s.epoch, sign_record_proof(rec.measured, rec.token, rec.stdout_bytes, rec.stderr_bytes))};
      return out;
    });
    owner_.write([&](State& s) { s.completed_queries[pending.operation_id] = reply; });
    send_reply<wire::Submit>(pending.frame_id, std::move(reply));
  }

  void on_read_session_event(PendingEngineCall pending, portal::pal_shell::Event ev, bool engine_rejected) {
    wire::ObservationWire reply{};
    if(engine_rejected) {
      reply.failure =
          w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "rejected", ev.error.empty() ? "ReadSession rejected" : ev.error)};
    } else {
      reply = owner_.write([&](State& s) -> wire::ObservationWire {
        wire::ObservationWire out{};
        auto it = s.session_to_record.find(pending.session_id);
        if(it != s.session_to_record.end()) {
          auto& rec = s.records.at(it->second);
          rec.apply_event(lease::access::make_ro(ev));
          out.snapshot =
              w::option<wire::SnapshotWire>{true, rec.to_snapshot(s.epoch, sign_record_proof(rec.measured, rec.token, rec.stdout_bytes, rec.stderr_bytes))};
        }
        return out;
      });
    }
    if(!pending.operation_id.empty()) {
      owner_.write([&](State& s) {
        wire::QueryWire receipt{{s.epoch, pending.operation_id},
                                static_cast<std::uint8_t>(reply.failure.present ? wire::QueryState::failed : wire::QueryState::complete),
                                reply.snapshot,
                                reply.failure,
                                {}};
        s.completed_queries[pending.operation_id] = std::move(receipt);
      });
    }
    send_reply<wire::ReadSession>(pending.frame_id, std::move(reply));
  }

  void on_control_event(PendingEngineCall pending, portal::pal_shell::Event ev, bool engine_rejected) {
    wire::QueryWire reply{};
    const auto epoch = owner_.borrow_ro().read([](State const& s) { return s.epoch; });
    reply.identity = {epoch, pending.operation_id};
    if(engine_rejected) {
      reply.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      reply.failure =
          w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "rejected", ev.error.empty() ? "Control rejected" : ev.error)};
    } else {
      reply = owner_.write([&](State& s) -> wire::QueryWire {
        wire::QueryWire out{};
        out.identity = {s.epoch, pending.operation_id};
        out.state = static_cast<std::uint8_t>(wire::QueryState::complete);
        auto it = s.session_to_record.find(pending.session_id);
        if(it != s.session_to_record.end()) {
          auto& rec = s.records.at(it->second);
          rec.apply_event(lease::access::make_ro(ev));
          if(pending.method_id == wire::ReleaseSession::id) {
            rec.session_released = true;
            rec.live_session = false;
          }
          if(pending.method_id == wire::Watch::id || pending.method_id == wire::Unwatch::id) core_.discard_event(rec.output_id);
          out.snapshot =
              w::option<wire::SnapshotWire>{true, rec.to_snapshot(s.epoch, sign_record_proof(rec.measured, rec.token, rec.stdout_bytes, rec.stderr_bytes))};
        }
        if(pending.method_id == wire::WriteInput::id) {
          out.control = w::option<wire::ControlReceiptWire>{true, {static_cast<std::uint8_t>(wire::ControlReceiptKind::input_accepted)}};
        } else if(pending.method_id == wire::Terminate::id) {
          out.control = w::option<wire::ControlReceiptWire>{true, {static_cast<std::uint8_t>(wire::ControlReceiptKind::cancel_requested)}};
        } else if(pending.method_id == wire::ReleaseSession::id) {
          out.control = w::option<wire::ControlReceiptWire>{true, {static_cast<std::uint8_t>(wire::ControlReceiptKind::released)}};
        } else if(pending.method_id == wire::Unwatch::id || pending.method_id == wire::Resize::id) {
          out.control = w::option<wire::ControlReceiptWire>{true, {static_cast<std::uint8_t>(wire::ControlReceiptKind::acknowledged)}};
        }
        return out;
      });
    }
    owner_.write([&](State& s) { s.completed_queries[pending.operation_id] = reply; });
    if(pending.method_id == wire::Watch::id) send_reply<wire::Watch>(pending.frame_id, std::move(reply));
    else if(pending.method_id == wire::Extend::id) send_reply<wire::Extend>(pending.frame_id, std::move(reply));
    else if(pending.method_id == wire::Unwatch::id) send_reply<wire::Unwatch>(pending.frame_id, std::move(reply));
    else if(pending.method_id == wire::Resize::id) send_reply<wire::Resize>(pending.frame_id, std::move(reply));
    else if(pending.method_id == wire::WriteInput::id) send_reply<wire::WriteInput>(pending.frame_id, std::move(reply));
    else if(pending.method_id == wire::Terminate::id) send_reply<wire::Terminate>(pending.frame_id, std::move(reply));
    else send_reply<wire::ReleaseSession>(pending.frame_id, std::move(reply));
  }

  void handle_engine_event(portal::pal_shell::Event ev) {
    struct WakeReads {
      Worker* owner;
      ~WakeReads() { owner->wake_reads(); }
    } wake{this};
    if(ev.request == 0) {
      on_unsolicited_event(std::move(ev));
      return;
    }

    auto pending = owner_.write([&](State& s) -> std::optional<PendingEngineCall> {
      auto it = s.pending_calls.find(ev.request);
      if(it == s.pending_calls.end()) return std::nullopt;
      auto call = std::move(it->second);
      s.pending_calls.erase(it);
      if(!call.operation_id.empty()) s.pending_ops.erase(call.operation_id);
      return call;
    });
    if(!pending) return;

    const bool engine_rejected = (ev.status == "rejected" || ev.status == "error");
    const bool counted = pending->counted;
    const std::string op_id = pending->operation_id;
    struct Settled {
      Worker* worker;
      std::string op_id;
      bool counted;
      bool failed;
      ~Settled() {
        if(counted) {
          worker->core_.settle_operation(std::move(op_id), failed);
          (void)worker->core_.settle_active_op();
        }
      }
    } settled{this, op_id, counted, engine_rejected};

    switch(pending->method_id) {
    case wire::Submit::id:
      on_submit_event(std::move(*pending), std::move(ev), engine_rejected);
      return;
    case wire::ReadSession::id:
      on_read_session_event(std::move(*pending), std::move(ev), engine_rejected);
      return;
    case wire::Watch::id:
    case wire::Extend::id:
    case wire::Unwatch::id:
    case wire::Resize::id:
    case wire::WriteInput::id:
    case wire::Terminate::id:
    case wire::ReleaseSession::id:
      on_control_event(std::move(*pending), std::move(ev), engine_rejected);
      return;
    case wire::ReadOutput::id: {
      wire::OutputReadReplyWire reply{};
      if(engine_rejected) {
        reply.failure = w::option<wire::FailureWire>{
            true, make_failure(contract::Extent::applied, "output_unavailable", ev.error.empty() ? "Output unavailable" : ev.error)};
      } else {
        std::string bytes = pending->read_stderr ? std::move(ev.stderr_bytes) : std::move(ev.stdout_bytes);
        reply.chunk =
            w::option<wire::OutputChunkWire>{true, wire::OutputChunkWire{pending->read_offset, std::move(bytes), pending->read_eof, pending->read_total}};
      }
      send_reply<wire::ReadOutput>(pending->frame_id, std::move(reply));
      return;
    }
    case wire::ReleaseOutput::id: {
      wire::ReceiptWire reply{};
      if(engine_rejected) {
        reply.failure = w::option<wire::FailureWire>{
            true, make_failure(contract::Extent::not_started, "output_release_failed", ev.error.empty() ? "Output release failed" : ev.error)};
      } else {
        owner_.write([&](State& s) {
          auto it = s.output_to_record.find(pending->output_id);
          if(it != s.output_to_record.end()) {
            auto& rec = s.records.at(it->second);
            rec.output_released = true;
            (void)core_.retire_output(rec.token);
            core_.discard_reservation(rec.operation_id);
          } else if(!pending->remote_token.empty()) {
            (void)core_.retire_output(pending->remote_token);
          }
        });
      }
      send_reply<wire::ReleaseOutput>(pending->frame_id, std::move(reply));
      return;
    }
    case wire::DeliveryReceipt::id: {
      wire::ReceiptWire reply{};
      if(engine_rejected) {
        reply.failure = w::option<wire::FailureWire>{
            true, make_failure(contract::Extent::not_started, "delivery_failed", ev.error.empty() ? "Acknowledge failed" : ev.error)};
      }
      send_reply<wire::DeliveryReceipt>(pending->frame_id, std::move(reply));
      return;
    }
    default:
      break;
    }
  }

  // --- Peer handshake & multiplexing ---

  void handle_peer_frame(std::uint64_t peer_id, channel_io::Frame frame) {
    auto stage = peers_.stage(peer_id);
    if(!stage) return;
    if(!engine_ || owner_.borrow_ro().read([](State const& s) noexcept { return s.closing; })) {
      reject_peer(peer_id);
      return;
    }
    rpc::envelope env{};
    if(rpc::read_envelope(w::view(frame.body), rpc::request_magic, env, limits_) != rpc::errc::ok) {
      reject_peer(peer_id);
      return;
    }
    auto epoch = owner_.borrow_ro().read([](State const& s) { return s.epoch; });
    if(*stage == domain::WireDfa::State::AwaitHello && env.method_id == auth::ConsumeGrant::id) {
      auto args = frame.id && boundary_.request ? decode_request<auth::ConsumeGrant>(env) : std::nullopt;
      if(!args) {
        reject_peer(peer_id);
        return;
      }
      auto request = std::move(std::get<0>(*args));
      if((request.method != "consume_privileged" && request.method != "consume_management") || !peers_.accept_grant(peer_id, frame.body.size())) {
        reject_peer(peer_id);
        return;
      }
      const auto stamp = owner_.write([&](State& s) -> std::uint64_t {
        if(s.replies.size() >= 256 || s.next_frame == std::numeric_limits<std::uint64_t>::max()) return 0;
        const auto id = s.next_frame++;
        s.replies.emplace(id, std::pair{peer_id, frame.id});
        s.grants.insert(id);
        return id;
      });
      if(!stamp) {
        reject_peer(peer_id);
        return;
      }
      boundary_.request(boundary_.target, BoundaryRequest{stamp, std::move(request.method), std::move(request.payload)});
      return;
    }
    if(*stage == domain::WireDfa::State::AwaitHello) {
      auto args = (frame.id && env.method_id == auth::Hello::id) ? decode_request<auth::Hello>(env) : std::nullopt;
      if(!args || std::get<0>(*args).protocol_version != auth::protocol_version) {
        reject_peer(peer_id);
        return;
      }
#ifdef PAL_SHELL_HAS_OPENSSL
      auto nonce = auth::random_nonce_hex();
      if(!nonce) {
        reject_peer(peer_id);
        return;
      }
#else
      // Authenticated listeners are unavailable without the crypto provider.
      std::optional<std::string> nonce;
      if(owner_.borrow_ro().read([](State const& s) noexcept { return s.auth_policy.require_auth; })) {
        reject_peer(peer_id);
        return;
      }
      nonce = hex_digest64(epoch);
#endif
      auto worker_id = owner_.borrow_ro().read([](State const& s) { return s.auth_policy.worker_id; });
      if(!peers_.accept_hello(peer_id, *nonce, frame.body.size())) {
        reject_peer(peer_id);
        return;
      }
      peer_reply<auth::Hello>(peer_id, frame.id, auth::HelloReplyWire{auth::protocol_version, std::move(worker_id), std::move(epoch), *nonce});
      return;
    }
    if(*stage == domain::WireDfa::State::AwaitAuth) {
      auto args = (frame.id && env.method_id == auth::Authenticate::id) ? decode_request<auth::Authenticate>(env) : std::nullopt;
      if(!args) {
        reject_peer(peer_id);
        return;
      }
      auto const& req = std::get<0>(*args);
      const auto nonce = peers_.nonce(peer_id);
      bool verified = false;
#ifdef PAL_SHELL_HAS_OPENSSL
      verified = owner_.borrow_ro().read([&](State const& s) {
        auto key = s.auth_policy.authorized_clients.find(req.client_id);
        if(key == s.auth_policy.authorized_clients.end()) return false;
        auto msg = auth::canonical_auth_message(nonce, s.auth_policy.worker_id, epoch, req.client_id);
        return msg && auth::ed25519_verify_hex(key->second, *msg, req.signature_hex);
      });
#endif
      if(!peers_.accept_auth(peer_id, verified, req.client_id, frame.body.size())) {
        peer_reply<auth::Authenticate>(
            peer_id, frame.id, auth::AuthReplyWire{false, {true, make_failure(contract::Extent::not_started, "auth_failed", "Client authentication failed")}});
        reject_peer(peer_id);
        return;
      }
      peer_reply<auth::Authenticate>(peer_id, frame.id, auth::AuthReplyWire{true, {}});
      wake_reads();
      return;
    }
    if(!peers_.accept_request(peer_id, frame.id, frame.body.size())) {
      reject_peer(peer_id);
      return;
    }
    // Socket request IDs are independent. A native correlation stamp routes
    // each accepted completion to its exact connection, never to a replacement.
    const auto stamp = owner_.write([&](State& s) -> std::uint64_t {
      if(s.replies.size() >= 256 || s.next_frame == std::numeric_limits<std::uint64_t>::max()) return 0;
      const auto id = s.next_frame++;
      s.replies.emplace(id, std::pair{peer_id, frame.id});
      return id;
    });
    if(!stamp) {
      reject_peer(peer_id);
      return;
    }
    frame.id = stamp;
    handle_frame(std::move(frame), env, std::move(epoch));
  }

  // --- Per-method RPC handlers ---

  void handle_boundary_call(std::uint64_t frame_id, rpc::envelope env) {
    auto args = decode_request<auth::BoundaryCall>(env);
    if(!args) {
      send_rpc_error(frame_id, env, rpc::errc::incompatible_schema);
      return;
    }
    auto req = std::move(std::get<0>(*args));
    const bool cold = req.method == "metadata" || req.method == "owned_query" || req.method.starts_with("file_") || req.method == "prepare_privileged" ||
                      req.method == "commit_privileged" || req.method == "privileged_query" || req.method == "privileged_session" ||
                      req.method == "privileged_observe" || req.method == "privileged_read" || req.method == "privileged_release" ||
                      req.method == "privileged_output";
    if(!cold || !boundary_.request) {
      send_reply<auth::BoundaryCall>(
          frame_id,
          auth::BoundaryReplyWire{{}, {true, make_failure(contract::Extent::not_started, "boundary_unavailable", "Matching file/helper boundary required")}});
      return;
    }
    boundary_.request(boundary_.target, BoundaryRequest{frame_id, std::move(req.method), std::move(req.payload)});
  }

  void handle_submit(std::uint64_t frame_id, rpc::envelope env, std::string epoch, std::string fingerprint) {
    auto args = decode_request<wire::Submit>(env);
    if(!args) {
      send_rpc_error(frame_id, env, rpc::errc::incompatible_schema);
      return;
    }
    auto req = std::move(std::get<0>(*args));
    wire::QueryWire out{};
    out.identity = {epoch, req.identity.operation};
    const auto check = common_worker::validate_submit({
        req.command,
        req.cwd,
        req.tty,
        req.stdin_text.present,
        req.stdin_text.present ? req.stdin_text.value.size() : 0,
        true,
        static_cast<std::int64_t>(req.wait_ms),
        req.timeout_ms.present,
        req.timeout_ms.present ? static_cast<std::int64_t>(req.timeout_ms.value) : 0,
        owner_.borrow_ro().read([](State const& s) noexcept { return s.stdin_supported; }),
        false,
    });
    if(!check.ok) {
      out.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, check.code, check.message)};
      send_reply<wire::Submit>(frame_id, std::move(out));
      return;
    }
    if(!req.identity.epoch.empty() && req.identity.epoch != epoch) {
      out.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::unknown, "runtime_changed", "Runtime identity changed")};
      send_reply<wire::Submit>(frame_id, std::move(out));
      return;
    }
    const int admission = claim_operation(req.identity.operation, std::move(fingerprint));
    if(admission == 0 && core_.draining()) {
      out.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      out.failure =
          w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "worker_draining", "Worker is not accepting new operations")};
      owner_.write([&](State& s) { s.completed_queries[req.identity.operation] = out; });
      core_.settle_operation(req.identity.operation, true);
      send_reply<wire::Submit>(frame_id, std::move(out));
      return;
    }
    if(admission == 2) {
      out.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      out.failure =
          w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "operation_conflict", "Operation ID already has different arguments")};
      send_reply<wire::Submit>(frame_id, std::move(out));
      return;
    }
    if(admission != 0 && admission != 1) {
      out.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "operation_capacity", "Operation journal full")};
      send_reply<wire::Submit>(frame_id, std::move(out));
      return;
    }
    if(admission == 1) {
      auto existing = owner_.borrow_ro().read([&](State const& s) -> std::optional<wire::QueryWire> {
        auto completed = s.completed_queries.find(req.identity.operation);
        if(completed != s.completed_queries.end()) return completed->second;
        wire::QueryWire q{};
        q.identity = {s.epoch, req.identity.operation};
        if(s.pending_ops.contains(req.identity.operation)) {
          q.state = static_cast<std::uint8_t>(wire::QueryState::pending);
          return q;
        }
        auto it = s.op_to_record.find(req.identity.operation);
        if(it != s.op_to_record.end()) {
          auto const& rec = s.records.at(it->second);
          q.state = static_cast<std::uint8_t>(wire::QueryState::complete);
          q.snapshot =
              w::option<wire::SnapshotWire>{true, rec.to_snapshot(s.epoch, sign_record_proof(rec.measured, rec.token, rec.stdout_bytes, rec.stderr_bytes))};
          return q;
        }
        return std::nullopt;
      });
      if(existing) {
        send_reply<wire::Submit>(frame_id, std::move(*existing));
        return;
      }
    }
    if(admission == 0 && !core_.reserve_output(req.identity.operation)) {
      out.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      out.failure =
          w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "output_capacity", "Release retained output before submitting")};
      owner_.write([&](State& s) { s.completed_queries[req.identity.operation] = out; });
      core_.settle_operation(req.identity.operation, true);
      send_reply<wire::Submit>(frame_id, std::move(out));
      return;
    }
    const auto req_id = next_engine_req_id();
    recovery::require(core_.admit_active_op());
    std::string shell_path;
    std::uint64_t output_limit = 0;
    owner_.write([&](State& s) {
      shell_path = s.shell_path;
      output_limit = s.output_limit;
      PendingEngineCall call{};
      call.frame_id = frame_id;
      call.method_id = wire::Submit::id;
      call.counted = true;
      call.operation_id = req.identity.operation;
      s.pending_calls.emplace(req_id, std::move(call));
      s.pending_ops.emplace(req.identity.operation, req_id);
    });
    std::optional<std::string> stdin_opt;
    if(req.stdin_text.present) stdin_opt = std::move(req.stdin_text.value);
    const int timeout_ms = req.timeout_ms.present ? static_cast<int>(req.timeout_ms.value) : 0;
    if((req.cwd == "~" || req.cwd.starts_with("~/"))) {
      if(auto* home = std::getenv("HOME")) req.cwd.replace(0, 1, home);
    }
    const auto eng_rc = engine_->try_launch(req_id, std::move(shell_path), std::move(req.command), std::move(req.cwd), req.tty, static_cast<int>(req.wait_ms),
                                            timeout_ms, /*inline_limit=*/0, output_limit, false, std::move(stdin_opt));
    if(!eng_rc.accepted()) {
      owner_.write([&](State& s) {
        s.pending_calls.erase(req_id);
        s.pending_ops.erase(req.identity.operation);
      });
      if(admission == 0) core_.discard_reservation(req.identity.operation);
      out.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "rejected", std::string(eng_rc.diagnostic()))};
      owner_.write([&](State& s) { s.completed_queries[req.identity.operation] = out; });
      core_.settle_operation(req.identity.operation, true);
      (void)core_.settle_active_op();
      send_reply<wire::Submit>(frame_id, std::move(out));
    }
  }

  void handle_query(channel_io::Frame frame, rpc::envelope env, std::string epoch, bool may_wait) {
    auto args = decode_request<wire::Query>(env);
    if(!args) {
      send_rpc_error(frame.id, env, rpc::errc::incompatible_schema);
      return;
    }
    auto const& req = std::get<0>(*args);
    if(may_wait && req.wait_ms && req.wait_ms <= 300000 && (req.epoch.empty() || req.epoch == epoch) &&
       owner_.borrow_ro().read([&](State const& s) { return s.pending_ops.contains(req.operation); })) {
      park_read(std::move(frame), req.operation, 0, false, req.wait_ms);
      return;
    }
    auto out = owner_.borrow_ro().read([&](State const& s) -> wire::QueryWire {
      wire::QueryWire q{};
      q.identity = {s.epoch, req.operation};
      if(!req.epoch.empty() && req.epoch != s.epoch) {
        q.state = static_cast<std::uint8_t>(wire::QueryState::failed);
        q.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::unknown, "runtime_changed", "Runtime identity changed")};
        return q;
      }
      if(s.pending_ops.contains(req.operation)) {
        q.state = static_cast<std::uint8_t>(wire::QueryState::pending);
        return q;
      }
      auto completed = s.completed_queries.find(req.operation);
      if(completed != s.completed_queries.end()) return completed->second;
      auto it = s.op_to_record.find(req.operation);
      if(it == s.op_to_record.end()) {
        q.state = static_cast<std::uint8_t>(wire::QueryState::failed);
        q.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::unknown, "execution_unknown", "No operation record")};
        return q;
      }
      auto const& rec = s.records.at(it->second);
      q.state = static_cast<std::uint8_t>(wire::QueryState::complete);
      q.snapshot =
          w::option<wire::SnapshotWire>{true, rec.to_snapshot(s.epoch, sign_record_proof(rec.measured, rec.token, rec.stdout_bytes, rec.stderr_bytes))};
      return q;
    });
    send_reply<wire::Query>(frame.id, std::move(out));
  }

  void handle_observe(std::uint64_t frame_id, rpc::envelope env) {
    auto args = decode_request<wire::Observe>(env);
    if(!args) {
      send_rpc_error(frame_id, env, rpc::errc::incompatible_schema);
      return;
    }
    auto const& req = std::get<0>(*args);
    auto out = owner_.borrow_ro().read([&](State const& s) -> wire::ObservationWire {
      wire::ObservationWire obs{};
      if(!req.epoch.empty() && req.epoch != s.epoch) {
        obs.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::unknown, "runtime_changed", "Runtime identity changed")};
        return obs;
      }
      auto it = s.records.find(req.session);
      if(it == s.records.end() || it->second.session_released) {
        obs.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "invalid_session", "Session is unknown or released")};
        return obs;
      }
      auto const& rec = it->second;
      obs.snapshot =
          w::option<wire::SnapshotWire>{true, rec.to_snapshot(s.epoch, sign_record_proof(rec.measured, rec.token, rec.stdout_bytes, rec.stderr_bytes))};
      return obs;
    });
    send_reply<wire::Observe>(frame_id, std::move(out));
  }

  void handle_read_session(channel_io::Frame frame, rpc::envelope env, std::string epoch, std::string fingerprint, bool may_wait) {
    auto args = decode_request<wire::ReadSession>(env);
    if(!args) {
      send_rpc_error(frame.id, env, rpc::errc::incompatible_schema);
      return;
    }
    auto const& req = std::get<0>(*args);
    if(!req.identity.epoch.empty() && req.identity.epoch != epoch) {
      wire::ObservationWire out{};
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::unknown, "runtime_changed", "Runtime identity changed")};
      send_reply<wire::ReadSession>(frame.id, std::move(out));
      return;
    }
    if(!req.operation.empty()) {
      const auto admission = claim_operation(req.operation, std::move(fingerprint));
      if(admission == 1) {
        auto prior = owner_.borrow_ro().read([&](State const& s) -> std::optional<wire::QueryWire> {
          auto found = s.completed_queries.find(req.operation);
          return found == s.completed_queries.end() ? std::nullopt : std::optional<wire::QueryWire>(found->second);
        });
        if(prior) {
          send_reply<wire::ReadSession>(frame.id, wire::ObservationWire{prior->snapshot, prior->failure});
          return;
        }
        if(may_wait) {
          park_read(std::move(frame), req.operation, 0, false, req.wait_ms ? std::min(req.wait_ms, 300000u) : 1);
          return;
        }
        send_reply<wire::ReadSession>(frame.id, wire::ObservationWire{});
        return;
      }
      if(admission != 0) {
        wire::ObservationWire out{};
        out.failure = {true,
                       make_failure(contract::Extent::not_started, admission == 2 ? "operation_conflict" : "operation_capacity", "Read was not admitted")};
        send_reply<wire::ReadSession>(frame.id, std::move(out));
        return;
      }
    }
    const auto req_id = next_engine_req_id();
    if(!req.operation.empty()) recovery::require(core_.admit_active_op());
    owner_.write([&](State& s) {
      PendingEngineCall call{};
      call.frame_id = frame.id;
      call.method_id = wire::ReadSession::id;
      call.counted = !req.operation.empty();
      call.operation_id = req.operation;
      call.session_id = req.identity.session;
      s.pending_calls.emplace(req_id, std::move(call));
      if(!req.operation.empty()) s.pending_ops.emplace(req.operation, req_id);
    });
    const auto rc = engine_->try_read(req_id, req.identity.session, static_cast<int>(req.wait_ms));
    if(!rc.accepted()) {
      owner_.write([&](State& s) {
        s.pending_calls.erase(req_id);
        s.pending_ops.erase(req.operation);
      });
      wire::ObservationWire out{};
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "rejected", std::string(rc.diagnostic()))};
      if(!req.operation.empty()) {
        owner_.write([&](State& s) {
          s.completed_queries[req.operation] =
              wire::QueryWire{{s.epoch, req.operation}, static_cast<std::uint8_t>(wire::QueryState::failed), {}, out.failure, {}};
        });
        core_.settle_operation(req.operation, true);
        (void)core_.settle_active_op();
      }
      send_reply<wire::ReadSession>(frame.id, std::move(out));
    }
  }

  void handle_read_events(channel_io::Frame frame, rpc::envelope env, std::string epoch, bool may_wait) {
    auto args = decode_request<wire::ReadEvents>(env);
    if(!args) {
      send_rpc_error(frame.id, env, rpc::errc::incompatible_schema);
      return;
    }
    auto const& req = std::get<0>(*args);
    if(may_wait && req.wait_ms && req.wait_ms <= 30000 && (req.epoch.empty() || req.epoch == epoch) && core_.events_page(req.cursor, 1).empty()) {
      park_read(std::move(frame), {}, req.cursor, true, req.wait_ms);
      return;
    }
    auto out = owner_.borrow_ro().read([&](State const& s) -> wire::EventBatchWire {
      wire::EventBatchWire batch{};
      batch.cursor = req.cursor;
      if(!req.epoch.empty() && req.epoch != s.epoch) {
        batch.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::unknown, "runtime_changed", "Runtime identity changed")};
        return batch;
      }
      for(auto const& entry : core_.events_page(req.cursor, 64)) {
        auto decoded = w::decode<w::record<wire::SnapshotWire>>(w::view{reinterpret_cast<std::uint8_t const*>(entry.payload.data()), entry.payload.size()});
        if(!decoded) continue;
        decoded.value.event_cursor = entry.cursor.value();
        batch.observations.push_back(std::move(decoded.value));
        batch.cursor = entry.cursor.value();
      }
      return batch;
    });
    send_reply<wire::ReadEvents>(frame.id, std::move(out));
  }

  void handle_read_output(std::uint64_t frame_id, rpc::envelope env, std::string epoch) {
    auto args = decode_request<wire::ReadOutput>(env);
    if(!args) {
      send_rpc_error(frame_id, env, rpc::errc::incompatible_schema);
      return;
    }
    auto const& req = std::get<0>(*args);
    if(!req.identity.epoch.empty() && req.identity.epoch != epoch) {
      wire::OutputReadReplyWire out{};
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::unknown, "runtime_changed", "Runtime identity changed")};
      send_reply<wire::ReadOutput>(frame_id, std::move(out));
      return;
    }
    auto identity = req.identity;
    if(identity.remote.present && identity.remote.value.empty()) {
      auto proof = core_.verify_snapshot(req.snapshot_proof);
      if(proof.ok) identity.remote.value = proof.token;
    }
    const std::uint64_t oid = resolve_output_id(std::move(identity));
    if(oid == 0) {
      wire::OutputReadReplyWire out{};
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "invalid_output", "Unknown output identity or snapshot")};
      send_reply<wire::ReadOutput>(frame_id, std::move(out));
      return;
    }
    const auto released = owner_.borrow_ro().read([&](State const& s) {
      auto found = s.output_to_record.find(oid);
      return found != s.output_to_record.end() && s.records.at(found->second).output_released;
    });
    if(released) {
      wire::OutputReadReplyWire out{};
      out.failure = {true, make_failure(contract::Extent::applied, "output_released", "Output has been released")};
      send_reply<wire::ReadOutput>(frame_id, std::move(out));
      return;
    }
    if(req.stream > 1 || !req.max_bytes) {
      wire::OutputReadReplyWire out{};
      out.failure = {true, make_failure(contract::Extent::not_started, "invalid_request", "Positive output length and valid stream required")};
      send_reply<wire::ReadOutput>(frame_id, std::move(out));
      return;
    }
    const bool is_stderr = (req.stream == 1);
    std::uint64_t stream_total = owner_.borrow_ro().read([&](State const& s) -> std::uint64_t {
      auto it = s.output_to_record.find(oid);
      if(it == s.output_to_record.end()) return 0;
      auto const& rec = s.records.at(it->second);
      return is_stderr ? rec.stderr_bytes : rec.stdout_bytes;
    });
    const bool proof_required = req.identity.remote.present || owner_.borrow_ro().read([](State const& s) noexcept { return s.auth_policy.require_auth; });
    if(proof_required) {
      auto proof = core_.verify_snapshot(req.snapshot_proof);
      const auto token = owner_.borrow_ro().read([&](State const& s) {
        auto it = s.output_to_record.find(oid);
        return it == s.output_to_record.end() ? std::string{} : s.records.at(it->second).token;
      });
      if(!proof.ok || proof.token != token || req.stream > 1) {
        wire::OutputReadReplyWire out{};
        out.failure = {true, make_failure(contract::Extent::not_started, "invalid_output", "Matching signed output snapshot required")};
        send_reply<wire::ReadOutput>(frame_id, std::move(out));
        return;
      }
      stream_total = std::min(stream_total, is_stderr ? proof.stderr_total : proof.stdout_total);
    }
    if(req.offset > stream_total) {
      wire::OutputReadReplyWire out{};
      out.failure = {true, make_failure(contract::Extent::not_started, "invalid_request", "Output offset exceeds signed length")};
      send_reply<wire::ReadOutput>(frame_id, std::move(out));
      return;
    }
    if(req.offset == stream_total) {
      wire::OutputReadReplyWire out{};
      out.chunk = w::option<wire::OutputChunkWire>{true, wire::OutputChunkWire{req.offset, {}, true, stream_total}};
      send_reply<wire::ReadOutput>(frame_id, std::move(out));
      return;
    }
    const std::uint64_t remaining = stream_total - req.offset;
    const std::uint32_t requested = req.max_bytes ? std::min<std::uint32_t>(req.max_bytes, 256u * 1024u) : 65536u;
    const std::uint32_t read_len = static_cast<std::uint32_t>(std::min<std::uint64_t>(requested, remaining));
    const bool eof = (req.offset + read_len >= stream_total);
    const auto req_id = next_engine_req_id();
    owner_.write([&](State& s) {
      PendingEngineCall call{};
      call.frame_id = frame_id;
      call.method_id = wire::ReadOutput::id;
      call.output_id = oid;
      call.read_offset = req.offset;
      call.read_max = read_len;
      call.read_total = stream_total;
      call.read_stderr = is_stderr;
      call.read_eof = eof;
      s.pending_calls.emplace(req_id, std::move(call));
    });
    const auto rc = engine_->try_read_output_chunk(req_id, oid, is_stderr, req.offset, read_len);
    if(!rc.accepted()) {
      owner_.write([&](State& s) { s.pending_calls.erase(req_id); });
      wire::OutputReadReplyWire out{};
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "rejected", std::string(rc.diagnostic()))};
      send_reply<wire::ReadOutput>(frame_id, std::move(out));
    }
  }

  void handle_release_output(std::uint64_t frame_id, rpc::envelope env, std::string epoch) {
    auto args = decode_request<wire::ReleaseOutput>(env);
    if(!args) {
      send_rpc_error(frame_id, env, rpc::errc::incompatible_schema);
      return;
    }
    auto const& req = std::get<0>(*args);
    if(!req.epoch.empty() && req.epoch != epoch) {
      wire::ReceiptWire out{};
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::unknown, "runtime_changed", "Runtime identity changed")};
      send_reply<wire::ReleaseOutput>(frame_id, std::move(out));
      return;
    }
    const std::uint64_t oid = resolve_output_id(req);
    if(oid == 0) {
      if(req.remote.present) (void)core_.retire_output(req.remote.value);
      send_reply<wire::ReleaseOutput>(frame_id, wire::ReceiptWire{});
      return;
    }
    const auto req_id = next_engine_req_id();
    owner_.write([&](State& s) {
      PendingEngineCall call{};
      call.frame_id = frame_id;
      call.method_id = wire::ReleaseOutput::id;
      call.output_id = oid;
      if(req.remote.present) call.remote_token = req.remote.value;
      s.pending_calls.emplace(req_id, std::move(call));
    });
    const auto rc = engine_->try_release_output(req_id, oid);
    if(!rc.accepted()) {
      owner_.write([&](State& s) { s.pending_calls.erase(req_id); });
      wire::ReceiptWire out{};
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "rejected", std::string(rc.diagnostic()))};
      send_reply<wire::ReleaseOutput>(frame_id, std::move(out));
    }
  }

  void handle_delivery_receipt(std::uint64_t frame_id, rpc::envelope env, std::string epoch) {
    auto args = decode_request<wire::DeliveryReceipt>(env);
    if(!args) {
      send_rpc_error(frame_id, env, rpc::errc::incompatible_schema);
      return;
    }
    auto const& req = std::get<0>(*args);
    if(!req.identity.epoch.empty() && req.identity.epoch != epoch) {
      wire::ReceiptWire out{};
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::unknown, "runtime_changed", "Runtime identity changed")};
      send_reply<wire::DeliveryReceipt>(frame_id, std::move(out));
      return;
    }
    const std::uint64_t oid = resolve_output_id(req.identity);
    std::uint64_t live_sid = 0;
    if(oid != 0) {
      live_sid = owner_.borrow_ro().read([&](State const& s) -> std::uint64_t {
        auto it = s.output_to_record.find(oid);
        if(it == s.output_to_record.end()) return 0;
        return s.records.at(it->second).session_id;
      });
    }
    if(live_sid == 0) {
      send_reply<wire::DeliveryReceipt>(frame_id, wire::ReceiptWire{});
      return;
    }
    const auto req_id = next_engine_req_id();
    owner_.write([&](State& s) {
      PendingEngineCall call{};
      call.frame_id = frame_id;
      call.method_id = wire::DeliveryReceipt::id;
      call.session_id = live_sid;
      s.pending_calls.emplace(req_id, std::move(call));
    });
    const bool is_term =
        req.state <= static_cast<std::uint8_t>(contract::ProcessState::failed) && contract::terminal(static_cast<contract::ProcessState>(req.state));
    const auto rc = engine_->try_acknowledge(req_id, live_sid, is_term);
    if(!rc.accepted()) {
      owner_.write([&](State& s) { s.pending_calls.erase(req_id); });
      wire::ReceiptWire out{};
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "rejected", std::string(rc.diagnostic()))};
      send_reply<wire::DeliveryReceipt>(frame_id, std::move(out));
    }
  }

  void handle_frame(channel_io::Frame frame, rpc::envelope env, std::string epoch, bool may_wait = true) {
    auto fingerprint = hex_digest64(std::string_view(reinterpret_cast<char const*>(frame.body.data()), frame.body.size()));
    switch(env.method_id) {
    case auth::BoundaryCall::id:
      handle_boundary_call(frame.id, env);
      return;
    case wire::Submit::id:
      handle_submit(frame.id, env, std::move(epoch), std::move(fingerprint));
      return;
    case wire::Query::id:
      handle_query(std::move(frame), env, std::move(epoch), may_wait);
      return;
    case wire::Observe::id:
      handle_observe(frame.id, env);
      return;
    case wire::ReadSession::id:
      handle_read_session(std::move(frame), env, std::move(epoch), std::move(fingerprint), may_wait);
      return;
    case wire::ReadEvents::id:
      handle_read_events(std::move(frame), env, std::move(epoch), may_wait);
      return;
    case wire::Watch::id: {
      auto args = decode_request<wire::Watch>(env);
      if(!args) {
        send_rpc_error(frame.id, env, rpc::errc::incompatible_schema);
        return;
      }
      auto const& req = std::get<0>(*args);
      dispatch_control<wire::Watch>(frame.id, req.identity, std::move(epoch), std::move(fingerprint), [&](std::uint64_t rid, std::uint64_t sid) {
        return engine_->try_watch(rid, sid, static_cast<int>(req.wait_ms), static_cast<int>(req.extend_ms));
      });
      return;
    }
    case wire::Extend::id: {
      auto args = decode_request<wire::Extend>(env);
      if(!args) {
        send_rpc_error(frame.id, env, rpc::errc::incompatible_schema);
        return;
      }
      auto const& req = std::get<0>(*args);
      dispatch_control<wire::Extend>(frame.id, req.identity, std::move(epoch), std::move(fingerprint),
                                     [&](std::uint64_t rid, std::uint64_t sid) { return engine_->try_extend(rid, sid, static_cast<int>(req.extend_ms)); });
      return;
    }
    case wire::Unwatch::id: {
      auto args = decode_request<wire::Unwatch>(env);
      if(!args) {
        send_rpc_error(frame.id, env, rpc::errc::incompatible_schema);
        return;
      }
      dispatch_control<wire::Unwatch>(frame.id, std::get<0>(*args), std::move(epoch), std::move(fingerprint),
                                      [&](std::uint64_t rid, std::uint64_t sid) { return engine_->try_unwatch(rid, sid); });
      return;
    }
    case wire::Resize::id: {
      auto args = decode_request<wire::Resize>(env);
      if(!args) {
        send_rpc_error(frame.id, env, rpc::errc::incompatible_schema);
        return;
      }
      auto const& req = std::get<0>(*args);
      dispatch_control<wire::Resize>(frame.id, req.identity, std::move(epoch), std::move(fingerprint),
                                     [&](std::uint64_t rid, std::uint64_t sid) { return engine_->try_resize(rid, sid, req.rows, req.columns); });
      return;
    }
    case wire::WriteInput::id: {
      auto args = decode_request<wire::WriteInput>(env);
      if(!args) {
        send_rpc_error(frame.id, env, rpc::errc::incompatible_schema);
        return;
      }
      auto req = std::move(std::get<0>(*args));
      dispatch_control<wire::WriteInput>(frame.id, req.identity, std::move(epoch), std::move(fingerprint),
                                         [&](std::uint64_t rid, std::uint64_t sid) { return engine_->try_write(rid, sid, std::move(req.text)); });
      return;
    }
    case wire::Terminate::id: {
      auto args = decode_request<wire::Terminate>(env);
      if(!args) {
        send_rpc_error(frame.id, env, rpc::errc::incompatible_schema);
        return;
      }
      dispatch_control<wire::Terminate>(frame.id, std::get<0>(*args), std::move(epoch), std::move(fingerprint),
                                        [&](std::uint64_t rid, std::uint64_t sid) { return engine_->try_terminate(rid, sid); });
      return;
    }
    case wire::ReleaseSession::id: {
      auto args = decode_request<wire::ReleaseSession>(env);
      if(!args) {
        send_rpc_error(frame.id, env, rpc::errc::incompatible_schema);
        return;
      }
      dispatch_control<wire::ReleaseSession>(frame.id, std::get<0>(*args), std::move(epoch), std::move(fingerprint),
                                             [&](std::uint64_t rid, std::uint64_t sid) { return engine_->try_release(rid, sid); });
      return;
    }
    case wire::ReadOutput::id:
      handle_read_output(frame.id, env, std::move(epoch));
      return;
    case wire::ReleaseOutput::id:
      handle_release_output(frame.id, env, std::move(epoch));
      return;
    case wire::DeliveryReceipt::id:
      handle_delivery_receipt(frame.id, env, std::move(epoch));
      return;
    default:
      owner_.write([](State& s) noexcept { ++s.rejected_frames; });
      send_rpc_error(frame.id, env, rpc::errc::unknown_method);
      return;
    }
  }

  std::uint64_t resolve_output_id(wire::OutputWire id) const {
    return owner_.borrow_ro().read([&](State const& s) -> std::uint64_t {
      if(id.local.present) {
        auto it = s.output_to_record.find(id.local.value);
        if(it != s.output_to_record.end()) return s.records.at(it->second).output_id;
        auto it2 = s.records.find(id.local.value);
        if(it2 != s.records.end()) return it2->second.output_id;
        return id.local.value;
      }
      if(id.remote.present) {
        auto it = s.token_to_record.find(id.remote.value);
        if(it != s.token_to_record.end()) return s.records.at(it->second).output_id;
      }
      return 0;
    });
  }

  template <class Method, class SubmitFn>
  void dispatch_control(std::uint64_t frame_id, wire::SessionControlWire ctrl, std::string epoch, std::string fingerprint, SubmitFn&& submit) {
    wire::QueryWire out{};
    out.identity = {epoch, ctrl.operation.operation};
    if(ctrl.operation.epoch != epoch || ctrl.session.epoch != epoch) {
      out.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      out.failure = {true, make_failure(contract::Extent::unknown, "runtime_changed", "Runtime identity changed")};
      send_reply<Method>(frame_id, std::move(out));
      return;
    }
    const auto admission = claim_operation(ctrl.operation.operation, std::move(fingerprint));
    if(admission == 1) {
      auto prior = owner_.borrow_ro().read([&](State const& s) -> std::optional<wire::QueryWire> {
        auto completed = s.completed_queries.find(ctrl.operation.operation);
        if(completed != s.completed_queries.end()) return completed->second;
        return std::nullopt;
      });
      if(prior) send_reply<Method>(frame_id, std::move(*prior));
      else {
        out.state = static_cast<std::uint8_t>(wire::QueryState::pending);
        send_reply<Method>(frame_id, std::move(out));
      }
      return;
    }
    if(admission != 0) {
      out.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      const auto code = admission == 2 ? "operation_conflict" : admission == -1 ? "worker_draining" : "operation_capacity";
      out.failure = {true, make_failure(contract::Extent::not_started, code, "Control was not admitted")};
      send_reply<Method>(frame_id, std::move(out));
      return;
    }
    if(core_.draining()) {
      out.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      out.failure = {true, make_failure(contract::Extent::not_started, "worker_draining", "Worker is not accepting new operations")};
      owner_.write([&](State& s) { s.completed_queries[ctrl.operation.operation] = out; });
      core_.settle_operation(ctrl.operation.operation, true);
      send_reply<Method>(frame_id, std::move(out));
      return;
    }
    const auto req_id = next_engine_req_id();
    recovery::require(core_.admit_active_op());
    owner_.write([&](State& s) {
      PendingEngineCall call{};
      call.frame_id = frame_id;
      call.method_id = Method::id;
      call.operation_id = ctrl.operation.operation;
      call.counted = true;
      call.session_id = ctrl.session.session;
      s.pending_calls.emplace(req_id, std::move(call));
      s.pending_ops.emplace(ctrl.operation.operation, req_id);
    });
    const auto rc = submit(req_id, ctrl.session.session);
    if(!rc.accepted()) {
      owner_.write([&](State& s) {
        s.pending_calls.erase(req_id);
        s.pending_ops.erase(ctrl.operation.operation);
      });
      out.state = static_cast<std::uint8_t>(wire::QueryState::failed);
      out.failure = w::option<wire::FailureWire>{true, make_failure(contract::Extent::not_started, "rejected", std::string(rc.diagnostic()))};
      owner_.write([&](State& s) { s.completed_queries[ctrl.operation.operation] = out; });
      core_.settle_operation(ctrl.operation.operation, true);
      (void)core_.settle_active_op();
      send_reply<Method>(frame_id, std::move(out));
    }
  }

public:
  Worker(uv_loop_t* loop, flux_foundry::uv_executor* executor, int fd, std::string epoch, std::string snapshot_key, std::string output_dir = {},
         std::uint64_t output_limit = 8u * 1024u * 1024u, std::uint64_t retained_limit = 64u * 1024u * 1024u, std::uint64_t operation_limit = 4096,
         AuthPolicy auth_policy = {}, bool pump_on_start = true)
      : state_(std::make_unique<State>()), owner_(lease::access::make_rw(*state_)),
        core_(epoch, std::move(snapshot_key), output_limit, retained_limit, operation_limit), loop_(loop), executor_(executor),
        reads_(loop, executor, ReadWaitCallbacks{this, &Worker::on_wait_registered, &Worker::on_wait_finished}) {
    owner_.write([&](State& s) {
      s.epoch = std::move(epoch);
      s.output_limit = output_limit;
      s.auth_policy = std::move(auth_policy);
    });
    auto created = portal::pal_shell::Engine::create(32, std::uint64_t{1} << 40, std::uint64_t{1} << 50, std::move(output_dir));
    if(auto* eng = std::get_if<std::unique_ptr<portal::pal_shell::Engine>>(&created)) {
      engine_ = std::move(*eng);
      (void)engine_->try_bind([this](portal::pal_shell::Event const& ev) {
        if(!executor_) return;
        portal::pal_shell::Event copy = ev;
        executor_->dispatch(flux_foundry::task_wrapper_sbo([this, e = std::move(copy)]() mutable noexcept { handle_engine_event(std::move(e)); }));
      });
    }
    if(fd >= 0) (void)attach(fd);
    if(pump_on_start && loop_) {
      (void)uv_run(loop_, UV_RUN_NOWAIT);
      (void)uv_run(loop_, UV_RUN_NOWAIT);
    }
  }

  Worker(Worker const&) = delete;
  Worker& operator=(Worker const&) = delete;
  ~Worker() { stop_and_join(); }

  bool engine_ready() const noexcept { return bool(engine_); }
  bool ready() const noexcept { return bool(engine_) && peers_.has_open(); }
  bool joined() const noexcept { return peers_.all_joined(); }

  bool attach(int fd) {
    if(!engine_ || owner_.borrow_ro().read([](State const& s) noexcept { return s.closing; })) return false;
    const bool authenticated = owner_.borrow_ro().read([](State const& s) noexcept { return !s.auth_policy.require_auth; });
    auto peer_id = peers_.attach(loop_, executor_, fd, authenticated, PeerCallbacks{this, &Worker::on_peer_frame, &Worker::on_peer_closed},
                                 [&](std::uint64_t pid) noexcept { return reads_.has_auth_peer(pid); });
    if(!peer_id) return false;
    if(!authenticated) {
      const auto wait_id = owner_.write([](State& s) noexcept { return s.next_frame++; });
      park_read(channel_io::Frame{wait_id, {}}, {}, 0, false, 30000, *peer_id);
    }
    return true;
  }

  void begin_stop() noexcept {
    owner_.write([](State& s) noexcept { s.closing = true; });
    reads_.cancel_all();
    (void)core_.begin_close();
    if(engine_) {
      (void)engine_->try_close();
      engine_.reset();
    }
    peers_.stop_all();
  }

  void stop_and_join() noexcept {
    owner_.write([](State& s) noexcept { s.closing = true; });
    reads_.cancel_all();
    (void)core_.begin_close();
    // The Engine physically joins before queued completion routes and channels
    // can retire. Peer disconnects never close the worker-wide execution owner.
    if(engine_) {
      (void)engine_->try_close();
      engine_.reset();
    }
    if(loop_) {
      (void)uv_run(loop_, UV_RUN_NOWAIT);
      (void)uv_run(loop_, UV_RUN_NOWAIT);
    }
    peers_.stop_all();
    if(loop_)
      while((!peers_.all_joined() || !reads_.empty()) && uv_loop_alive(loop_)) (void)uv_run(loop_, UV_RUN_ONCE);
    peers_.clear();
    (void)core_.finish_close();
  }

  bool set_draining(bool value) noexcept { return core_.set_draining(value); }
  OutputInspection inspect_output(std::string token) const {
    return owner_.borrow_ro().read([&](State const& s) -> OutputInspection {
      auto found = s.token_to_record.find(token);
      if(found == s.token_to_record.end()) return {};
      auto const& record = s.records.at(found->second);
      if(record.output_released) return {};
      return {record.to_snapshot(s.epoch, sign_record_proof(record.measured, record.token, record.stdout_bytes, record.stderr_bytes)),
              record.observed.stdout_path, record.observed.stderr_path};
    });
  }
  common_worker::IndexReply index(unsigned action, std::string operation, std::uint64_t generation, std::string first, std::string second, bool flag) {
    return core_.index(action, std::move(operation), generation, std::move(first), std::move(second), flag);
  }
  common_worker::IndexReply helper_quota(unsigned action, std::string operation) { return core_.helper_quota(action, std::move(operation)); }
  std::array<std::uint64_t, 4> counts() const {
    auto result = owner_.borrow_ro().read([](State const& s) {
      std::array<std::uint64_t, 4> out{};
      for(auto const& [id, record] : s.records) {
        out[0] += record.live_session && !record.session_released;
        out[1] += !record.output_released;
      }
      return out;
    });
    result[2] = core_.reserved_bytes();
    result[3] = core_.draining();
    return result;
  }
  void set_stdin_supported(bool supported) {
    owner_.write([&](State& s) noexcept { s.stdin_supported = supported; });
  }
  void set_shell(std::string shell) {
    owner_.write([&](State& s) { s.shell_path = std::move(shell); });
  }
  void set_boundary(BoundaryRoute route) noexcept { boundary_ = route; }
  bool boundary_reply(std::uint64_t id, std::string payload) {
    if(!owner_.borrow_ro().read([&](State const& s) { return s.replies.contains(id); })) return false;
    const bool grant = owner_.write([&](State& s) { return s.grants.erase(id) != 0; });
    if(grant) send_reply<auth::ConsumeGrant>(id, auth::BoundaryReplyWire{std::move(payload), {}});
    else send_reply<auth::BoundaryCall>(id, auth::BoundaryReplyWire{std::move(payload), {}});
    return true;
  }
  std::uint64_t rejected_frames() const noexcept {
    return owner_.borrow_ro().read([](State const& s) noexcept { return s.rejected_frames; });
  }
  bool dfa_rejected() const noexcept { return peers_.dfa_rejected(); }
  bool authenticated() const noexcept { return peers_.authenticated(); }
  bool peer_closed() const noexcept { return peers_.any_closed(); }
  std::uint64_t reserved_bytes() const noexcept { return core_.reserved_bytes(); }
};
} // namespace pal::shell::service::standalone_worker
#endif
