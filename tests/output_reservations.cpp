#include "native/service/output_reservations.hpp"
#include <cstdlib>
#include <limits>
using Owner = pal::shell::service::OutputReservations;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  using Admission = Owner::Admission;
  Owner owner(7, 20);
  CHECK(owner.valid() && owner.available() && owner.count() == 0);
  CHECK(owner.reserve("one") == Admission::reserved);
  CHECK(owner.reserve("two") == Admission::reserved);
  CHECK(owner.reserved_bytes() == 14 && !owner.available());
  CHECK(owner.reserve("one") == Admission::existing);
  CHECK(owner.reserve("three") == Admission::capacity);
  CHECK(owner.reserve("") == Admission::invalid_identity);
  CHECK(owner.reserve(std::string(129, 'x')) == Admission::invalid_identity);
  CHECK(owner.reserve(std::string("a\0b", 3)) == Admission::invalid_identity);
  CHECK(!owner.release("missing") && owner.count() == 2);
  CHECK(owner.release("one") && owner.available());
  CHECK(!owner.release("one"));
  CHECK(owner.reserve("three") == Admission::reserved);
  CHECK(owner.reserved_bytes() == 14);
  Owner disabled(0, 20);
  CHECK(!disabled.valid() && !disabled.available());
  CHECK(disabled.reserve("one") == Admission::capacity);
  Owner inverted(21, 20);
  CHECK(!inverted.valid() && !inverted.available());
  const auto maximum = std::numeric_limits<std::uint64_t>::max();
  Owner largest(maximum, maximum);
  CHECK(largest.reserve("one") == Admission::reserved);
  CHECK(largest.reserved_bytes() == maximum);
  CHECK(largest.reserve("two") == Admission::capacity);
  CHECK(largest.release("one") && largest.reserved_bytes() == 0);
}
