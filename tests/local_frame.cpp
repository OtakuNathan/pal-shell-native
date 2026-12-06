#include "native/domain/local_frame.hpp"
#include <cstdlib>
#include <limits>
using Frame = pal::shell::domain::LocalFrame;
using Id = pal::shell::contract::RequestId;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  Frame frame;
  CHECK(frame.header(8) && frame.length() == 8);
  CHECK(frame.complete(Id{1}) && !frame.complete(Id{2}) && frame.last() == Id{1});
  CHECK(frame.next() && frame.length() == 0 && !frame.next());
  CHECK(frame.header(Frame::limit) && frame.complete(Id{3}));
  CHECK(frame.next() && frame.header(9));
  CHECK(!frame.complete(Id{3}) && frame.state() == Frame::State::Failed);
  CHECK(!frame.next() && !frame.header(9) && frame.last() == Id{3});
  for(auto length : {0u, 7u, Frame::limit + 1u, std::numeric_limits<std::uint32_t>::max()}) {
    Frame invalid;
    CHECK(!invalid.header(length) && invalid.state() == Frame::State::Failed);
  }
  Frame zero;
  CHECK(zero.header(8) && !zero.complete(Id{}));
  Frame exhausted;
  CHECK(exhausted.header(8) && exhausted.complete(Id{std::numeric_limits<std::uint64_t>::max()}));
  CHECK(exhausted.next() && exhausted.header(8) && !exhausted.complete(Id{}));
}
