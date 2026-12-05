// Passive file resource owner exercised with exceptions disabled.
#ifdef _WIN32
#include "output_windows.h"
#else
#include "output_files.h"
#endif
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string_view>

using portal::pal_shell::OutputFiles;
using pal::shell::contract::ByteCursor;
using pal::shell::io::OutputSizeFailure;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "output owner noexception line %d: %s\n", __LINE__, #x);                                                                            \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
int main() {
  auto unknown = OutputFiles::size(-1);
  CHECK(std::holds_alternative<OutputSizeFailure>(unknown) && std::get<OutputSizeFailure>(unknown).error == EBADF);
  auto result = OutputFiles::create({}, true);
  CHECK(std::holds_alternative<std::unique_ptr<OutputFiles>>(result));
  auto owner = std::get<std::unique_ptr<OutputFiles>>(std::move(result));
  auto empty = OutputFiles::size(owner->out);
  CHECK(std::holds_alternative<ByteCursor>(empty) && std::get<ByteCursor>(empty).value() == 0);
  constexpr std::string_view fixture = "passive fixture";
  auto written = owner->append(std::span<const char>(fixture.data(), fixture.size()), false);
  CHECK(written.complete() && written.written == fixture.size());
  auto measured = OutputFiles::size(owner->out);
  CHECK(std::holds_alternative<ByteCursor>(measured) && std::get<ByteCursor>(measured).value() == fixture.size());
  auto read = owner->read(false, fixture.size());
  CHECK(read.complete() && read.bytes == fixture);
  auto short_read = owner->read(false, fixture.size() + 1);
  CHECK(!short_read.complete() && short_read.bytes == fixture);
  CHECK(!owner->release() && !owner->release());
  CHECK(std::holds_alternative<OutputSizeFailure>(OutputFiles::size(owner->out)));
}
