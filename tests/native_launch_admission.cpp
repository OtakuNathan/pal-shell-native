#include "runtime.h"
#include <atomic>
#include <cstdlib>
#include <latch>
#include <new>
using namespace portal::pal_shell;
using pal::shell::contract::LaunchResourceFailure;
using pal::shell::domain::LaunchAdmission;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
static std::atomic<bool> reject{false};
static std::atomic<int> allocation_countdown{0};
static bool deny_allocation() {
  if(reject.exchange(false)) return true;
  if(allocation_countdown > 0) return --allocation_countdown == 0;
  return false;
}
void* operator new(size_t size, const std::nothrow_t&) noexcept {
  if(deny_allocation()) return nullptr;
  return ::operator new(size);
}
void* operator new(size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
  if(deny_allocation()) return nullptr;
  return ::operator new(size, align);
}
int main() {
  // Both the public Engine owner and its Impl allocation fail before a
  // reactor exists; destruction must not wait for a shutdown receipt.
  for(int allocation = 1; allocation <= 2; ++allocation) {
    allocation_countdown = allocation;
    auto result = Engine::create(1);
    CHECK(std::get<EngineInitFailure>(result).stage == EngineInitStage::allocation);
    CHECK(allocation_countdown == 0);
  }
  Engine engine(2, 100, 102);
  Event completed;
  std::atomic<int> events{0};
  std::latch done{1};
  engine.bind([&](const Event& event) {
    CHECK(event.request == 3);
    ++events; completed = event; done.count_down();
  });
  auto invalid = engine.try_launch(1, "relative", "exit 0", "", false, 5000, 0, 4096, 0, false);
  CHECK(std::get<LaunchAdmission>(invalid.result()) == LaunchAdmission::command_path);
  auto privilege = engine.try_launch(10, "/bin/sh", "exit 0", "", true, 0, 0, 0, 0, true);
  CHECK(std::get<LaunchAdmission>(privilege.result()) == LaunchAdmission::privilege_pty_conflict);
  reject = true;
  auto allocation = engine.try_launch(2, "/bin/sh", "exit 0", "", false, 5000, 0, 4096, 0, false);
  CHECK(std::get<LaunchResourceFailure>(allocation.result()) == LaunchResourceFailure::allocation);
  CHECK(!reject);
  CHECK(engine.try_launch(3, "/bin/sh", "exit 7", "", false, 5000, 0, 4096, 0, false).accepted());
  done.wait();
  CHECK(completed.status == "exited" && completed.has_returncode && completed.returncode == 7);
  auto exhausted = engine.try_launch(4, "/bin/sh", "exit 0", "", false, 5000, 0, 4096, 0, false);
  CHECK(std::get<LaunchResourceFailure>(exhausted.result()) == LaunchResourceFailure::identity_exhausted);
  engine.close();
  CHECK(events == 1);
}
