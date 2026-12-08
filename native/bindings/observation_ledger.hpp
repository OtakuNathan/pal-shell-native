#pragma once
#include "native/service/observation_ledger.hpp"
#include <lease/lease.hpp>
#include <thread>

namespace portal::pal_shell {
class ObservationLedger;
using ObservationInput = ::pal::shell::domain::ObservationSnapshotInput;
using SessionPatch = ::pal::shell::service::SessionPatch;
using SessionRead = ::pal::shell::service::ObservationLedger::PolicyRead;
using PendingInput = ::pal::shell::service::PendingInput;
struct ObservationReply : ::pal::shell::service::ObservationLedger::Reply {
  using Core = ::pal::shell::service::ObservationLedger;
  ObservationLedger* publication = nullptr; // Mandatory Portal route, pinned by its receiver for this synchronous conversion only.
  enum class Compensation { event, claim, capture, session, work, pending };
  Compensation compensation = Compensation::event;
  ObservationReply(Core::Reply value) : Core::Reply(value) {}
  ObservationReply(Core::Code code) : Core::Reply{code} {}
};
class ObservationLedger final {
  using Core = ::pal::shell::service::ObservationLedger;
  const std::thread::id thread_ = std::this_thread::get_id();
  Core owner_;
  lease::access::exclusive_access<Core> writer_{lease::access::make_rw(owner_)};
  template <class F> ObservationReply write(F fn) {
    if(std::this_thread::get_id() != thread_) return {Core::Code::wrong_owner};
    return writer_.write(std::move(fn));
  }
  template <class F> ObservationReply read(F fn) const {
    if(std::this_thread::get_id() != thread_) return {Core::Code::wrong_owner};
    auto reader = writer_.borrow_ro();
    return reader.read(std::move(fn));
  }

public:
  // Bounded metadata turns are confined to this host callback thread. No I/O,
  // Python callback or loan escapes a turn; the GIL is not its owner authority.
  explicit ObservationLedger(bool) {}
  ObservationLedger(ObservationLedger const&) = delete;
  ObservationReply pending_prepare(std::string call, std::string turn, std::string recovery, PendingInput input, std::uint64_t flags) {
    auto reply = write([&](Core& core) {
      if(flags > 63) return Core::Reply{Core::Code::invalid};
      return core.pending_prepare(std::move(call), std::move(turn), std::move(recovery), std::move(input), static_cast<unsigned>(flags));
    });
    if(reply.code == Core::Code::ok) {
      reply.publication = this;
      reply.compensation = ObservationReply::Compensation::pending;
    }
    return reply;
  }
  int pending_publish(std::uint64_t stamp) {
    return static_cast<int>(write([=](Core& core) { return core.pending_publish(stamp); }).code);
  }
  int pending_discard(std::uint64_t stamp) {
    return static_cast<int>(write([=](Core& core) { return core.pending_discard(stamp); }).code);
  }
  ObservationReply pending_flags(std::uint64_t stamp) const {
    return read([=](Core const& core) { return core.pending_flags(stamp); });
  }
  int pending_mark(std::uint64_t stamp, std::uint64_t flag) {
    return static_cast<int>(
        write([=](Core& core) { return flag > 63 ? Core::Reply{Core::Code::invalid} : core.pending_mark(stamp, static_cast<unsigned>(flag)); }).code);
  }
  int pending_reserve(std::uint64_t stamp, std::uint64_t limit) {
    return static_cast<int>(write([=](Core& core) { return core.pending_reserve(stamp, limit); }).code);
  }
  int pending_erase(std::uint64_t stamp) {
    return static_cast<int>(write([=](Core& core) { return core.pending_erase(stamp); }).code);
  }
  int pending_clear() {
    return static_cast<int>(write([](Core& core) { return core.pending_clear(); }).code);
  }
  ObservationReply pending_work(bool filtered, std::uint64_t target) const {
    return read([=](Core const& core) { return core.pending_work(filtered, target); });
  }
  ObservationReply pending_matching(PendingInput input, bool retire) {
    return write([&](Core& core) { return core.pending_matching(input, retire); });
  }
  int pending_commit(std::uint64_t stamp) {
    auto reply = write([=](Core& core) { return core.pending_commit(stamp); });
    // Small integer receipt uses CPython's cached integers, with no tuple allocation after retirement.
    return reply.code == Core::Code::ok ? static_cast<int>(reply.value) : -static_cast<int>(reply.code);
  }
  ObservationReply work_begin(std::string session, bool preparing, std::uint64_t node) {
    auto reply = write([&](Core& core) { return core.work_begin(std::move(session), preparing, node); });
    if(reply.code == Core::Code::ok) {
      reply.publication = this;
      reply.compensation = ObservationReply::Compensation::work;
    }
    return reply;
  }
  int work_start(std::uint64_t ticket) {
    return static_cast<int>(write([=](Core& core) { return core.work_start(ticket); }).code);
  }
  int work_finish(std::uint64_t ticket) {
    return static_cast<int>(write([=](Core& core) { return core.work_finish(ticket); }).code);
  }
  int work_abort(std::uint64_t ticket) {
    return static_cast<int>(write([=](Core& core) { return core.work_abort(ticket); }).code);
  }
  ObservationReply ready() const {
    return read([](Core const& core) { return core.ready(); });
  }
  ObservationReply session_prepare(std::string key, SessionPatch patch) {
    auto reply = write([&](Core& core) { return core.session_prepare(std::move(key), std::move(patch)); });
    if(reply.code == Core::Code::ok) {
      reply.publication = this;
      reply.compensation = ObservationReply::Compensation::session;
    }
    return reply;
  }
  int session_publish(std::uint64_t stamp) {
    return static_cast<int>(write([=](Core& core) { return core.session_publish(stamp); }).code);
  }
  int session_discard(std::uint64_t stamp) {
    return static_cast<int>(write([=](Core& core) { return core.session_discard(stamp); }).code);
  }
  int session_update(std::uint64_t stamp, SessionPatch patch) {
    return static_cast<int>(write([&](Core& core) { return core.session_update(stamp, std::move(patch)); }).code);
  }
  int session_erase(std::uint64_t stamp) {
    return static_cast<int>(write([=](Core& core) { return core.session_erase(stamp); }).code);
  }
  int session_unset(std::uint64_t stamp, std::string name) {
    return static_cast<int>(write([&](Core& core) { return core.session_unset(stamp, name); }).code);
  }
  ObservationReply session_work(bool filtered, std::uint64_t target) const {
    return read([=](Core const& core) { return core.session_work(filtered, target); });
  }
  ObservationReply session_scope(std::string key) const {
    return read([&](Core const& core) { return core.session_scope(key); });
  }
  SessionRead session_get(std::uint64_t stamp, std::string name) const {
    if(std::this_thread::get_id() != thread_) return {{Core::Code::wrong_owner}, {}};
    auto reader = writer_.borrow_ro();
    return reader.read([&](Core const& core) { return core.session_get(stamp, name); });
  }
  ObservationReply capture(std::string session, ObservationInput input) {
    auto result = write([&](Core& core) { return core.capture(std::move(session), std::move(input)); });
    if(result.code == Core::Code::ok) {
      result.publication = this;
      result.compensation = ObservationReply::Compensation::capture;
    }
    return result;
  }
  int publish_capture(std::uint64_t stamp) {
    return static_cast<int>(write([=](Core& core) { return core.publish_capture(stamp); }).code);
  }
  int discard_capture(std::uint64_t stamp) {
    return static_cast<int>(write([=](Core& core) { return core.discard_capture(stamp); }).code);
  }
  int matches_snapshot(std::string session, ObservationInput input) const {
    return static_cast<int>(read([&](Core const& core) { return core.matches_snapshot(session, std::move(input)); }).code);
  }
  ObservationReply offer(std::string session, std::string key, std::string identity, std::uint64_t revision, ObservationInput input) {
    auto result = write([&](Core& core) {
      auto projected = ::pal::shell::domain::observation_projection(std::move(input));
      if(!projected) return Core::Reply{Core::Code::invalid};
      return core.offer(std::move(session), std::move(key), std::move(identity), projected->order.sequence.value(), revision,
                        projected->order.bytes.stdout_bytes.value(), projected->order.bytes.stderr_bytes.value(), projected->order.watch.value(),
                        projected->order.terminal);
    });
    if(result.code == Core::Code::ok && result.generation) result.publication = this;
    return result;
  }
  int prepared(std::uint64_t id) {
    return static_cast<int>(write([=](Core& core) { return core.prepared(id); }).code);
  }
  int eligible(std::uint64_t id, bool ready, bool claimed) const {
    return static_cast<int>(read([=](Core const& core) { return core.eligible(id, ready, claimed); }).code);
  }
  ObservationReply claim(std::uint64_t id) {
    auto result = write([=](Core& core) { return core.claim(id); });
    if(result.code == Core::Code::ok) {
      result.publication = this;
      result.compensation = ObservationReply::Compensation::claim;
    }
    return result;
  }
  int release(std::uint64_t id, std::uint64_t generation) {
    return static_cast<int>(write([=](Core& core) { return core.release(id, generation); }).code);
  }
  int finish(std::uint64_t id, std::uint64_t generation, bool delivered, bool event_covered = false) {
    return static_cast<int>(write([=](Core& core) { return core.finish(id, generation, delivered, event_covered); }).code);
  }
  int acknowledge(std::uint64_t id, std::uint64_t generation) {
    return static_cast<int>(write([=](Core& core) { return core.acknowledge(id, generation); }).code);
  }
  int retire(std::uint64_t id) {
    return static_cast<int>(write([=](Core& core) { return core.retire(id); }).code);
  }
  int cover(std::string session, std::string key, std::uint64_t event) {
    return static_cast<int>(write([&](Core& core) { return core.cover(std::move(session), std::move(key), event); }).code);
  }
  ObservationReply frontier(std::string key) const {
    return read([&](Core const& core) { return core.frontier(key); });
  }
  ObservationReply coverage_count() const {
    return read([](Core const& core) { return core.coverage_count(); });
  }
  int forget(std::string session) {
    return static_cast<int>(write([&](Core& core) { return core.forget(session); }).code);
  }
  int close() {
    return static_cast<int>(write([](Core& core) { return core.close(); }).code);
  }
};
}
