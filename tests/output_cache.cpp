#include "native/service/output_cache.hpp"
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <thread>
#include <poll.h>
namespace cache = pal::shell::service::output_cache;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "output cache %d: %s\n", __LINE__, #x);                                                                                             \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
#error "Output cache business fixture requires disabled exceptions"
#endif
static std::atomic<bool> entered = false, released = false;
static cache::Status ready(cache::Service& service, cache::Id id) {
  const auto deadline = uv_hrtime() + 10000000000ULL;
  while(uv_hrtime() < deadline) {
    CHECK(service.drive() == 0);
    auto r = service.cache_inspect(id);
    CHECK(r.code == 0);
    if(r.stage) return r;
    pollfd fd{service.backend_fd(), POLLIN, 0};
    CHECK(poll(&fd, 1, 100) >= 0);
  }
  CHECK(false);
  return {};
}
static void finish_empty(cache::Service& service, cache::Id id) {
  auto r = ready(service, id);
  CHECK(r.stage == 3 && !r.error);
  CHECK(service.cache_retire(id) == 0);
}
int main() {
  auto root = std::filesystem::temp_directory_path() / ("shell-output-cache-" + std::to_string(uv_hrtime()));
  CHECK(std::filesystem::create_directory(root));
  {
    cache::Service service(root.string());
    CHECK(service.status() == 0);
    auto first = service.cache_begin(1, "epoch", "out", 300000, 0, true);
    CHECK(first.code == 0 && first.ticket);
    auto offered = ready(service, first.ticket);
    CHECK(offered.stage == 1 && offered.offset == 0 && offered.length == 262144);
    CHECK(service.cache_begin(1, "epoch", "out", 1, 0, false).code == 7);
    CHECK(service.cache_accept(first.ticket) == 0);
    cache::Buffer bytes;
    std::string body(262144, 'x');
    CHECK(bytes.append(body.data(), body.size()));
    cache::before_physical_io = [](cache::Mode mode) noexcept {
      if(mode != cache::Mode::write) return;
      entered.store(true, std::memory_order_release);
      while(!released.load(std::memory_order_acquire)) std::this_thread::yield();
    };
    CHECK(service.cache_chunk(first.ticket, std::move(bytes), 0, 300000) == 0);
    const auto deadline = uv_hrtime() + 5000000000ULL;
    while(!entered.load(std::memory_order_acquire) && uv_hrtime() < deadline) {
      service.drive();
      std::this_thread::yield();
    }
    CHECK(entered.load());
    CHECK(service.cache_cancel(first.ticket) == 0);
    CHECK(service.cache_inspect(first.ticket).stage == 0 && service.io_pending() == 1);
    CHECK(service.cache_retire(first.ticket) == 7); // FF cancellation is not physical join.
    released.store(true, std::memory_order_release);
    auto cancelled = ready(service, first.ticket);
    CHECK(cancelled.stage == 3 && cancelled.error == UV_ECANCELED);
    cache::before_physical_io = nullptr;
    CHECK(service.cache_retire(first.ticket) == 0);
    auto resumed = service.cache_begin(1, "epoch", "out", 300000, 0, true);
    offered = ready(service, resumed.ticket);
    CHECK(offered.offset == 262144 && offered.length == 37856); // Applied write facts survived cancellation.
    CHECK(service.cache_accept(resumed.ticket) == 0);
    cache::Buffer rest;
    std::string suffix(37856, 'z');
    CHECK(rest.append(suffix.data(), suffix.size()));
    CHECK(service.cache_chunk(resumed.ticket, std::move(rest), 262144, 300000) == 0);
    auto done = ready(service, resumed.ticket);
    CHECK(done.stage == 3 && !done.error);
    auto value = service.cache_result(resumed.ticket);
    CHECK(!value.code && !value.error && value.bytes[0].size == 300000);
    CHECK(value.bytes[0].bytes[262143] == 'x' && value.bytes[0].bytes[262144] == 'z');
    auto old_path = value.paths[0];
    CHECK(service.cache_use(resumed.ticket) == 0 && service.cache_inspect(resumed.ticket).stage == 5);
    CHECK(service.cache_forget(1, "epoch", "out").code == 7);
    CHECK(service.cache_retire(resumed.ticket) == 7);
    CHECK(service.cache_cancel(resumed.ticket) == 0 && service.cache_inspect(resumed.ticket).stage == 6);
    CHECK(service.io_pending() == 1 && service.cache_retire(resumed.ticket) == 7);
    CHECK(service.cache_used(resumed.ticket) == 0);
    CHECK(service.cache_retire(resumed.ticket) == 0);
    cache::LocalInput local;
    local.paths[0] = old_path;
    local.totals[0] = 8;
    local.offsets[0] = 262140;
    auto borrowed = service.cache_local_begin("local", "range", std::move(local), true);
    CHECK(borrowed.code == 0 && ready(service, borrowed.ticket).stage == 3);
    auto interval = service.cache_result(borrowed.ticket);
    CHECK(!interval.code && !interval.error && interval.bytes[0].size == 8);
    CHECK(interval.bytes[0].bytes[3] == 'x' && interval.bytes[0].bytes[4] == 'z');
    CHECK(service.cache_use(borrowed.ticket) == 0 && service.cache_retire(borrowed.ticket) == 7);
    CHECK(service.cache_used(borrowed.ticket) == 0 && service.cache_retire(borrowed.ticket) == 0);
    CHECK(std::filesystem::exists(old_path) && service.cache_count() == 1);
    std::array<cache::Id, 32> uses{};
    for(unsigned i = 0; i < uses.size(); ++i) {
      cache::LocalInput input;
      input.paths[0] = old_path;
      input.totals[0] = 8;
      auto r = service.cache_local_begin("local-use", std::to_string(i), std::move(input), false);
      CHECK(r.code == 0 && ready(service, r.ticket).stage == 3 && service.cache_use(r.ticket) == 0);
      uses[i] = r.ticket;
    }
    cache::LocalInput nested;
    nested.paths[0] = old_path;
    nested.totals[0] = 8;
    auto leaf = service.cache_local_begin("local-use", "nested-preview", std::move(nested), true);
    CHECK(leaf.code == 0);
    finish_empty(service, leaf.ticket);
    for(auto id : uses) CHECK(service.cache_used(id) == 0 && service.cache_retire(id) == 0);
    cache::LocalInput invalid;
    invalid.paths[0] = old_path;
    invalid.totals[0] = std::numeric_limits<cache::Id>::max();
    CHECK(service.cache_local_begin("local", "invalid", std::move(invalid), true).code == 1);
    CHECK(service.cache_accept(first.ticket) == 2 && service.cache_result(first.ticket).code == 2);
    auto other = service.cache_begin(2, "epoch", "out", 0, 0, false);
    finish_empty(service, other.ticket);
    auto epoch = service.cache_begin(1, "new", "out", 0, 0, false);
    finish_empty(service, epoch.ticket);
    CHECK(service.cache_count() == 3);
    auto forgotten = service.cache_forget(1, "epoch", "out");
    finish_empty(service, forgotten.ticket);
    CHECK(service.cache_count() == 2 && !std::filesystem::exists(old_path));
    auto host = service.cache_begin(5, "epoch", "host", 1, 0, false);
    CHECK(ready(service, host.ticket).stage == 1 && service.cache_accept(host.ticket) == 0);
    CHECK(service.cache_cancel(host.ticket) == 0 && service.cache_inspect(host.ticket).stage == 4);
    CHECK(service.cache_retire(host.ticket) == 7 && service.io_pending() == 1);
    CHECK(service.cache_returned(host.ticket) == 0 && service.cache_inspect(host.ticket).stage == 3);
    CHECK(service.cache_retire(host.ticket) == 0);
    auto host_release = service.cache_forget(5, "epoch", "host");
    finish_empty(service, host_release.ticket);
    auto split = service.cache_begin(4, "capacity", "split", 8 * 1024 * 1024, 0, false);
    CHECK(split.code == 0 && ready(service, split.ticket).stage == 1);
    CHECK(service.cache_cancel(split.ticket) == 0 && service.cache_retire(split.ticket) == 0);
    CHECK(service.cache_begin(4, "capacity", "split", 0, 1, false).code == 5);
    auto split_release = service.cache_forget(4, "capacity", "split");
    finish_empty(service, split_release.ticket);
    // Reserve 64 MiB before any response exists. Logical reservation does not
    // depend on Python payloads or already-downloaded file lengths.
    for(unsigned i = 0; i < 8; ++i) {
      auto full = service.cache_begin(3, "capacity", std::to_string(i), 8 * 1024 * 1024, 0, false);
      CHECK(full.code == 0 && ready(service, full.ticket).stage == 1);
      CHECK(service.cache_cancel(full.ticket) == 0 && service.cache_retire(full.ticket) == 0);
    }
    CHECK(service.cache_begin(3, "capacity", "excess", 1, 0, false).code == 5);
    auto shrinking = service.cache_begin(3, "capacity", "0", 0, 0, false);
    finish_empty(service, shrinking.ticket);
    CHECK(service.cache_begin(3, "capacity", "still-full", 1, 0, false).code == 5); // Smaller snapshots cannot return retained capacity.
    int foreign = 0;
    std::thread stranger([&] { foreign = service.cache_begin(1, "foreign", "out", 0, 0, false).code; });
    stranger.join();
    CHECK(foreign == 10);
    auto all = service.cache_forget(0, "", "", true);
    finish_empty(service, all.ticket);
    CHECK(service.cache_count() == 0 && service.io_pending() == 0);
    CHECK(std::filesystem::is_empty(root));
    CHECK(service.cache_begin(1, "epoch", "closed", 0, 0, false).code == 9);
    CHECK(service.shutdown() == 0);
  }
  CHECK(std::filesystem::remove(root));
  std::puts("native output cache I/O, cancellation and resource retirement verified");
}
