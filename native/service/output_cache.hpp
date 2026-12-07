#pragma once
#include "native/service/host_recovery.hpp"
#include "native/service/output_cache_io.hpp"
#define SM_DEF "native/domain/output_cache.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::service::output_cache {
struct Phase final : jacquard::ShellOutputCache::Machine<Phase> {
  struct Rules {
    template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Phase&) const noexcept { return true; }
  };
  using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
};
static_assert(Phase::validate_rulebook());
struct Key {
  Id target = 0;
  std::string epoch, output;
  enum class Source { worker, local } source = Source::worker;
  bool operator==(Key const&) const noexcept = default;
};
class Service;
struct Status {
  int code = 0;
  Id ticket = 0;
  unsigned stage = 0, stream = 0; // 0 I/O/planning, 1 RPC offer, 2 RPC active, 3 ready/joined, 4 RPC drain, 5 use, 6 use drain.
  Id offset = 0, length = 0, total = 0;
  int error = 0;
  Service* publication = nullptr;
};
struct Value {
  int code = 0, error = 0;
  std::array<std::string, 2> paths;
  std::array<Buffer, 2> bytes;
};
struct LocalInput {
  std::array<std::string, 2> paths;
  std::array<Id, 2> totals{}, offsets{};
  std::array<bool, 2> inlined{};
  std::array<Buffer, 2> bytes;
};
class Service : public host_recovery::Service {
  static constexpr std::size_t cache_capacity = 256, request_capacity = 32, drain_slot = request_capacity;
  static constexpr std::size_t use_first = drain_slot + 1, use_capacity = 256, request_slots = use_first + use_capacity;
  static constexpr Id output_limit = 8 * 1024 * 1024, retained_limit = 64 * 1024 * 1024, chunk_limit = 256 * 1024;
  struct Stream {
    std::string path;
    Id saved = 0;
    bool exists = false;
  };
  struct Record {
    Id stamp, busy = 0, reserved = 0;
    Key key;
    std::array<Stream, 2> streams;
    std::array<Id, 2> maxima{};
    bool external = false;
  };
  struct Request {
    Id ticket;
    std::size_t record;
    std::array<Id, 2> totals;
    bool load, removing, all;
    unsigned stream = 0;
    Phase phase;
    cancellation::Control io;
    Mode mode = Mode::create;
    Id write_offset = 0;
    int error = 0;
    bool abandoned = false;
    std::array<bool, 2> loaded{};
    std::array<Buffer, 2> bytes;
    std::array<Id, 2> offsets{};
    Request(Id ticket, std::size_t record, std::array<Id, 2> totals, bool load, bool removing, bool all) noexcept
        : ticket(ticket), record(record), totals(totals), load(load), removing(removing), all(all) {}
  };
  struct Inventory {
    std::array<std::unique_ptr<Record>, cache_capacity> records;
    std::array<std::unique_ptr<Request>, request_slots> requests;
    Id next = 1;
    bool closed = false, accepting = true;
    Request* find(Id id) noexcept {
      for(auto& r : requests)
        if(r && r->ticket == id) return r.get();
      return nullptr;
    }
    Request const* find(Id id) const noexcept {
      for(auto const& r : requests)
        if(r && r->ticket == id) return r.get();
      return nullptr;
    }
  } inventory_;
  lease::access::exclusive_access<Inventory> owner_{lease::access::make_rw(inventory_)};
  struct Route {
    Service* service;
  } route_{this}; // Mandatory after-work ABI, pinned until every request physically joins.
  lease::access::exclusive_access<Route> route_owner_{lease::access::make_rw(route_)};
  using Reader = decltype(route_owner_.borrow_ro());
  std::string directory_;
  int init_ = 0;
  bool drained_ = false;
  static void require(bool b) noexcept { host_recovery::require(b); }
  static unsigned stage(Request const& r) noexcept {
    return r.phase.state() == Phase::State::Joined || r.phase.state() == Phase::State::Ready ? 3
           : r.phase.state() == Phase::State::Offered                                        ? 1
           : r.phase.state() == Phase::State::InFlight                                       ? 2
           : r.phase.state() == Phase::State::HostDraining                                   ? 4
           : r.phase.state() == Phase::State::Using                                          ? 5
           : r.phase.state() == Phase::State::UseDraining                                    ? 6
                                                                                             : 0;
  }
  void completed(Id id, ::pal::native_v1::execution::logical::Receipt<IoResult> result) noexcept {
    owner_.write([&](Inventory& root) noexcept {
      auto* r = root.find(id);
      require(r);
      auto* record = root.records[r->record].get();
      require(record && record->busy == id);
      auto& stream = record->streams[r->stream];
      auto& value = result.value;
      // Real I/O facts survive a cancelled/failed operation. Never infer saved
      // bytes from an RPC response or from a host task's cancellation status.
      if(value.created) stream.exists = true;
      if(value.removed) {
        stream.exists = false;
        stream.saved = 0;
      }
      if(r->mode == Mode::write) {
        require(stream.saved == r->write_offset);
        stream.saved += value.written;
      }
      auto error = result.code == ::pal::native_v1::execution::logical::Code::ok ? value.error : UV_ENOMEM;
      if(r->phase.state() == Phase::State::Cancelling) {
        r->error = error ? error : UV_ECANCELED;
        require(r->phase.template dispatch<Phase::Event::Feedback>());
      } else if(error) {
        r->error = error;
        require(r->phase.template dispatch<Phase::Event::Fail>());
      } else {
        if(r->mode == Mode::read) {
          r->loaded[r->stream] = true;
          r->bytes[r->stream] = std::move(value.data);
        }
        require(r->phase.template dispatch<Phase::Event::Feedback>());
      }
      r->io = {};
    });
    pump(id);
    auto abandoned = owner_.borrow_ro().read([&](Inventory const& root) {
      auto* r = root.find(id);
      return r && r->abandoned && stage(*r) == 3;
    });
    if(abandoned) (void)cache_retire(id);
  }
  struct Sink {
    Reader route;
    Id ticket;
    void operator()(::pal::native_v1::execution::logical::Receipt<IoResult> result) noexcept {
      route.read([&](Route const& path) noexcept { path.service->completed(ticket, std::move(result)); });
    }
  };
  void pump(Id id) noexcept {
    struct Launch {
      std::optional<IoRequest> io;
      cancellation::Control control;
    };
    auto next = owner_.write([&](Inventory& root) noexcept {
      auto* r = root.find(id);
      if(!r || r->phase.state() != Phase::State::Planning) return Launch{};
      for(;;) {
        auto* record = root.records[r->record].get();
        require(record && record->busy == id);
        if(r->stream == 2) {
          if(r->removing) {
            root.records[r->record].reset();
            if(r->all) {
              std::size_t index = cache_capacity;
              for(std::size_t i = 0; i < cache_capacity; ++i)
                if(root.records[i]) {
                  index = i;
                  break;
                }
              if(index != cache_capacity) {
                require(!root.records[index]->busy);
                root.records[index]->busy = id;
                r->record = index;
                r->stream = 0;
                continue;
              }
            }
          }
          require(r->phase.template dispatch<Phase::Event::Finish>());
          return Launch{};
        }
        auto& stream = record->streams[r->stream];
        Mode mode;
        if(r->removing) {
          if(record->external || !stream.exists) {
            ++r->stream;
            continue;
          }
          mode = Mode::remove;
        } else if(record->external) {
          if(r->load && !r->loaded[r->stream] && !stream.path.empty()) mode = Mode::read;
          else {
            ++r->stream;
            continue;
          }
        } else if(!stream.exists) mode = Mode::create;
        else if(stream.saved < r->totals[r->stream]) {
          require(r->phase.template dispatch<Phase::Event::Offer>());
          return Launch{};
        } else if(r->load && !r->loaded[r->stream]) mode = Mode::read;
        else {
          ++r->stream;
          continue;
        }
        auto control = cancellation::make();
        if(!control) {
          r->error = UV_ENOMEM;
          require(r->phase.template dispatch<Phase::Event::Fail>());
          return Launch{};
        }
        r->mode = mode;
        r->io = control;
        require(r->phase.template dispatch<Phase::Event::Submit>());
        return Launch{IoRequest{mode, stream.path, r->offsets[r->stream], r->totals[r->stream], {}}, std::move(control)};
      }
    });
    if(next.io)
      backend::start<IoOperation>(owner_loop(), std::move(*next.io), backend::Receiver<IoOperation, Sink>{Sink{route_owner_.borrow_ro(), id}},
                                  std::move(next.control));
  }

public:
  explicit Service(std::string directory) : directory_(std::move(directory)) {
    if(directory_.empty() || directory_.find('\0') != std::string::npos || !files::native_path(directory_).is_absolute()) init_ = UV_EINVAL;
  }
  ~Service() {
    if(drained_) return;
    require(owner_thread());
    // Cold facade destruction also compensates an unpublished request. No host
    // callback can lose its facade: the outer FF bridge pins it through return.
    auto ids = owner_.write([](Inventory& root) {
      std::array<Id, request_slots> result{};
      std::size_t n = 0;
      for(auto& r : root.requests)
        if(r) {
          r->abandoned = true;
          result[n++] = r->ticket;
        }
      return result;
    });
    for(auto id : ids)
      if(id) {
        (void)cache_cancel(id);
        // Accepted RPC callbacks retain their facade through Returned feedback.
        require(cache_inspect(id).stage != 4 && cache_inspect(id).stage != 6);
        if(cache_inspect(id).stage == 3) (void)cache_retire(id);
      }
    auto drain = [&] {
      while(io_pending()) {
        (void)drive();
        if(io_pending() && owner_loop()) uv_run(owner_loop(), UV_RUN_ONCE);
      }
    };
    drain();
    auto cleanup = cache_forget(0, "", "", true);
    if(!cleanup.code && cleanup.ticket) {
      drain();
      (void)cache_retire(cleanup.ticket);
    }
  }
  int status() const noexcept { return init_ ? init_ : host_recovery::Service::status(); }
  int backend_fd() noexcept { return owner_loop() ? uv_backend_fd(owner_loop()) : -1; }
  host_recovery::Reply start(std::string key, std::string identity, bool terminal, unsigned maximum = 5, std::string scope = {}) {
    if(!owner_thread()) return {10};
    if(scope != "cache-cleanup" && !owner_.borrow_ro().read([](Inventory const& root) { return root.accepting && !root.closed; })) return {9};
    return host_recovery::Service::start(std::move(key), std::move(identity), terminal, maximum, std::move(scope));
  }
  int cache_stop() {
    if(!owner_thread()) return 10;
    owner_.write([](Inventory& root) { root.accepting = false; });
    return 0;
  }
  Status cache_begin(Id target, std::string epoch, std::string output, Id out, Id err, bool load) {
    if(!owner_thread()) return {10};
    auto result = owner_.write([&](Inventory& root) noexcept {
      if(root.closed || !root.accepting) return Status{9};
      if(epoch.empty() || output.empty() || epoch.size() > 4096 || output.size() > 4096 || epoch.find('\0') != std::string::npos ||
         output.find('\0') != std::string::npos)
        return Status{1};
      if(out > output_limit || err > output_limit - out) return Status{5};
      Key key{target, std::move(epoch), std::move(output)};
      std::size_t index = cache_capacity, empty = cache_capacity, slot = request_capacity;
      Id used = 0;
      for(std::size_t i = 0; i < cache_capacity; ++i) {
        if(!root.records[i]) {
          empty = i;
          continue;
        }
        used += root.records[i]->reserved;
        if(root.records[i]->key == key) index = i;
      }
      for(std::size_t i = 0; i < request_capacity; ++i)
        if(!root.requests[i]) {
          slot = i;
          break;
        }
      if(slot == request_capacity) return Status{5};
      if(index != cache_capacity && root.records[index]->busy) return Status{7};
      const Id previous = index == cache_capacity ? 0 : root.records[index]->reserved;
      const Id max_out = index == cache_capacity ? out : std::max(out, root.records[index]->maxima[0]);
      const Id max_err = index == cache_capacity ? err : std::max(err, root.records[index]->maxima[1]);
      if(max_out > output_limit - max_err) return Status{5};
      const Id reserve = max_out + max_err;
      if(used - previous > retained_limit - reserve || (index == cache_capacity && empty == cache_capacity)) return Status{5};
      if(!root.next || root.next == std::numeric_limits<Id>::max()) return Status{6};
      auto ticket = root.next++;
      auto request = std::unique_ptr<Request>(new(std::nothrow) Request(ticket, index == cache_capacity ? empty : index, {out, err}, load, false, false));
      if(!request) return Status{5};
      if(index == cache_capacity) {
        auto stamp = root.next++;
        auto record = std::unique_ptr<Record>(new(std::nothrow) Record{stamp, 0, reserve, std::move(key), {}});
        if(!record) return Status{5};
        for(unsigned s = 0; s < 2; ++s) record->streams[s].path = directory_ + "/" + std::to_string(stamp) + (s ? ".stderr" : ".stdout");
        root.records[empty] = std::move(record);
        index = empty;
      }
      root.records[index]->reserved = reserve;
      root.records[index]->maxima = {max_out, max_err};
      root.records[index]->busy = ticket;
      root.requests[slot] = std::move(request);
      return Status{0, ticket};
    });
    if(!result.code) {
      pump(result.ticket);
      result.publication = this;
    }
    return result;
  }
  Status cache_forget(Id target, std::string epoch, std::string output, bool all = false) {
    if(!owner_thread()) return {10};
    auto result = owner_.write([&](Inventory& root) noexcept {
      if(root.closed && !all) return Status{9};
      std::size_t index = cache_capacity, slot = all ? drain_slot : request_slots;
      Key key{target, std::move(epoch), std::move(output)};
      for(std::size_t i = 0; i < cache_capacity; ++i)
        if(root.records[i] && (all || root.records[i]->key == key)) {
          if(root.records[i]->busy) return Status{7};
          if(index == cache_capacity) index = i;
        }
      if(all) {
        for(auto const& r : root.requests)
          if(r && stage(*r) != 3) return Status{7};
        if(root.requests[drain_slot]) return Status{7};
        root.closed = true;
      } else
        for(std::size_t i = 0; i < request_capacity; ++i)
          if(!root.requests[i]) {
            slot = i;
            break;
          }
      if(!all && slot == request_slots && !root.requests[drain_slot]) slot = drain_slot;
      if(index == cache_capacity) return Status{0, 0, 3};
      if(slot == request_slots) return Status{5};
      if(!root.next) return Status{6};
      auto ticket = root.next++;
      auto request = std::unique_ptr<Request>(new(std::nothrow) Request(ticket, index, {}, false, true, all));
      if(!request) return Status{5};
      root.records[index]->busy = ticket;
      root.requests[slot] = std::move(request);
      return Status{0, ticket};
    });
    if(!result.code && result.ticket) {
      pump(result.ticket);
      result.publication = this;
    }
    return result;
  }
  Status cache_inspect(Id id) const {
    if(!owner_thread()) return {10};
    return owner_.borrow_ro().read([&](Inventory const& root) noexcept {
      auto* r = root.find(id);
      if(!r) return Status{2};
      Status result{0, id, stage(*r), r->stream, 0, 0, 0, r->error};
      if(result.stage == 1 || result.stage == 2) {
        auto const& stream = root.records[r->record]->streams[r->stream];
        result.offset = stream.saved;
        result.total = r->totals[r->stream];
        result.length = std::min(chunk_limit, result.total - result.offset);
      }
      return result;
    });
  }
  Status cache_local_begin(std::string epoch, std::string output, LocalInput input, bool load) {
    if(!owner_thread()) return {10};
    auto result = owner_.write([&](Inventory& root) noexcept {
      if(root.closed || !root.accepting) return Status{9};
      if(epoch.empty() || output.empty() || epoch.size() > 4096 || output.size() > 4096 || epoch.find('\0') != std::string::npos ||
         output.find('\0') != std::string::npos)
        return Status{1};
      for(unsigned s = 0; s < 2; ++s) {
        const auto bound = static_cast<Id>(std::numeric_limits<std::int64_t>::max());
        if(input.offsets[s] > bound || input.totals[s] > bound - input.offsets[s]) return Status{1};
        if(!input.paths[s].empty() && (input.paths[s].find('\0') != std::string::npos || !files::native_path(input.paths[s]).is_absolute())) return Status{1};
        if(input.totals[s] && input.paths[s].empty() && !input.inlined[s]) return Status{1};
        if(input.inlined[s] && input.bytes[s].size != input.totals[s]) return Status{1};
      }
      Key key{0, std::move(epoch), std::move(output), Key::Source::local};
      std::size_t index = cache_capacity, slot = request_capacity;
      for(std::size_t i = 0; i < cache_capacity; ++i) {
        if(!root.records[i]) index = i;
        else if(root.records[i]->key == key) return Status{7};
      }
      for(std::size_t i = 0; i < request_capacity; ++i)
        if(!root.requests[i]) {
          slot = i;
          break;
        }
      if(index == cache_capacity || slot == request_capacity) return Status{5};
      if(!root.next || root.next == std::numeric_limits<Id>::max()) return Status{6};
      auto ticket = root.next++;
      auto request = std::unique_ptr<Request>(new(std::nothrow) Request(ticket, index, input.totals, load, false, false));
      auto record = std::unique_ptr<Record>(new(std::nothrow) Record{root.next++, ticket, 0, std::move(key), {}});
      if(!request || !record) return Status{5};
      record->external = true;
      request->offsets = input.offsets;
      for(unsigned s = 0; s < 2; ++s) {
        record->streams[s].path = input.inlined[s] ? std::string{} : std::move(input.paths[s]);
        request->loaded[s] = input.inlined[s];
        request->bytes[s] = std::move(input.bytes[s]);
      }
      root.records[index] = std::move(record);
      root.requests[slot] = std::move(request);
      return Status{0, ticket};
    });
    if(!result.code) {
      pump(result.ticket);
      result.publication = this;
    }
    return result;
  }
  int cache_accept(Id id) {
    if(!owner_thread()) return 10;
    return owner_.write([&](Inventory& root) {
      auto* r = root.find(id);
      return !r ? 2 : r->phase.template dispatch<Phase::Event::Accept>() ? 0 : 7;
    });
  }
  int cache_chunk(Id id, Buffer data, Id offset, Id total) {
    if(!owner_thread()) return 10;
    struct Launch {
      int code;
      std::optional<IoRequest> request;
      cancellation::Control control;
    };
    auto next = owner_.write([&](Inventory& root) noexcept {
      auto* r = root.find(id);
      if(!r) return Launch{2, {}, {}};
      if(r->phase.state() != Phase::State::InFlight) return Launch{7, {}, {}};
      auto& stream = root.records[r->record]->streams[r->stream];
      const auto expected = r->totals[r->stream];
      if(offset != stream.saved || total != expected || !data.size || data.size > std::min(chunk_limit, expected - stream.saved)) return Launch{1, {}, {}};
      auto control = cancellation::make();
      if(!control) return Launch{5, {}, {}};
      r->mode = Mode::write;
      r->write_offset = stream.saved;
      r->io = control;
      require(r->phase.template dispatch<Phase::Event::Write>());
      return Launch{0, IoRequest{Mode::write, stream.path, stream.saved, 0, std::move(data)}, std::move(control)};
    });
    if(next.request)
      backend::start<IoOperation>(owner_loop(), std::move(*next.request), backend::Receiver<IoOperation, Sink>{Sink{route_owner_.borrow_ro(), id}},
                                  std::move(next.control));
    return next.code;
  }
  int cache_cancel(Id id) {
    if(!owner_thread()) return 10;
    auto control = owner_.write([&](Inventory& root) noexcept {
      auto* r = root.find(id);
      if(!r || stage(*r) == 3) return cancellation::Control{};
      if(r->phase.template dispatch<Phase::Event::Cancel>()) r->error = UV_ECANCELED;
      return r->io;
    });
    if(control) control->cancel();
    return 0;
  }
  int cache_returned(Id id) {
    if(!owner_thread()) return 10;
    return owner_.write([&](Inventory& root) {
      auto* r = root.find(id);
      if(!r) return 2;
      if(r->phase.state() != Phase::State::HostDraining) return 0;
      return r->phase.template dispatch<Phase::Event::Returned>() ? 0 : 7;
    });
  }
  int cache_use(Id id) {
    if(!owner_thread()) return 10;
    return owner_.write([&](Inventory& root) {
      for(std::size_t i = 0; i < use_first; ++i) {
        auto* r = root.requests[i].get();
        if(!r || r->ticket != id) continue;
        if(r->error || r->removing || r->phase.state() != Phase::State::Ready) return 7;
        std::size_t use = request_slots;
        for(std::size_t n = use_first; n < request_slots; ++n)
          if(!root.requests[n]) {
            use = n;
            break;
          }
        if(use == request_slots) return 5;
        require(r->phase.template dispatch<Phase::Event::Use>());
        // Host file-use loans do not occupy physical I/O slots while Pal or a
        // nested bounded preview reader is still using the captured files.
        root.requests[use] = std::move(root.requests[i]);
        return 0;
      }
      return root.find(id) ? 7 : 2;
    });
  }
  int cache_used(Id id) {
    if(!owner_thread()) return 10;
    return owner_.write([&](Inventory& root) {
      auto* r = root.find(id);
      if(!r) return 2;
      if(r->phase.state() != Phase::State::Using && r->phase.state() != Phase::State::UseDraining) return 0;
      return r->phase.template dispatch<Phase::Event::Used>() ? 0 : 7;
    });
  }
  Value cache_result(Id id) const {
    if(!owner_thread()) return {10};
    return owner_.borrow_ro().read([&](Inventory const& root) {
      auto* r = root.find(id);
      if(!r) return Value{2};
      if(stage(*r) != 3) return Value{7};
      Value value;
      value.error = r->error;
      if(!r->removing && root.records[r->record]) {
        for(unsigned s = 0; s < 2; ++s) {
          value.paths[s] = root.records[r->record]->streams[s].path;
          if(!value.bytes[s].append(r->bytes[s].bytes.get(), r->bytes[s].size)) return Value{5};
        }
      }
      return value;
    });
  }
  int cache_retire(Id id) {
    if(!owner_thread()) return 10;
    return owner_.write([&](Inventory& root) noexcept {
      for(auto& r : root.requests)
        if(r && r->ticket == id) {
          if(stage(*r) != 3) return 7;
          if(r->phase.state() == Phase::State::Ready) require(r->phase.template dispatch<Phase::Event::Retire>());
          if(auto* record = root.records[r->record].get(); record && record->busy == id) {
            if(record->external) root.records[r->record].reset();
            else record->busy = 0;
          }
          r.reset();
          return 0;
        }
      return 2;
    });
  }
  int cache_abandon(Id id) {
    if(!owner_thread()) return 10;
    owner_.write([&](Inventory& root) {
      if(auto* r = root.find(id)) r->abandoned = true;
    });
    (void)cache_cancel(id);
    if(cache_inspect(id).stage == 3) (void)cache_retire(id);
    return 0;
  }
  int cache_count() const {
    if(!owner_thread()) return -10;
    return owner_.borrow_ro().read([](Inventory const& root) {
      int count = 0;
      for(auto const& r : root.records) count += bool(r);
      return count;
    });
  }
  int io_pending() const {
    if(!owner_thread()) return -10;
    return owner_.borrow_ro().read([](Inventory const& root) {
      int count = 0;
      for(auto const& r : root.requests) count += bool(r) && stage(*r) != 3;
      return count;
    });
  }
  int close() {
    if(!owner_thread()) return 10;
    (void)cache_stop();
    return host_recovery::Service::close();
  }
  int shutdown() {
    if(!owner_thread()) return 10;
    (void)cache_stop();
    if(io_pending() || cache_count()) return 7;
    auto code = host_recovery::Service::shutdown();
    if(!code) drained_ = true;
    return code;
  }
};
}
