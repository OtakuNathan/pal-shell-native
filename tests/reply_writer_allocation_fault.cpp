// Exception-enabled dependency seam: exercise the FF allocation boundary
// while the factory caller itself is compiled with exceptions disabled.
#include <cstddef>
#include <new>
bool deny_executor_allocation = false;
extern "C" void* __real__Znwm(std::size_t);
extern "C" void* __wrap__Znwm(std::size_t size) {
  if(deny_executor_allocation) {
    deny_executor_allocation = false;
    throw std::bad_alloc();
  }
  return __real__Znwm(size);
}
