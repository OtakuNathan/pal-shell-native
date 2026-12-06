#include <atomic>
#include <cstddef>
#include <new>
std::atomic<bool> deny_local_read_allocation{false};
extern "C" void* __real__Znwm(std::size_t);
extern "C" void* __wrap__Znwm(std::size_t size) {
  if(deny_local_read_allocation.exchange(false)) throw std::bad_alloc();
  return __real__Znwm(size);
}
