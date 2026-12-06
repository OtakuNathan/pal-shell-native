// Passive socketpair fixture. It never loads an Engine or dispatches commands.
#include "native/io/local_frame_reader.hpp"
#include "native/io/owner_thread.hpp"
#include <array>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
using namespace pal::shell::io;
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "frame reader fixture %d: %s\n", __LINE__, #x); std::abort(); } } while(false)
struct Pair {
  int fd[2];
  Pair() { CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0); }
  ~Pair() { close(fd[0]); close(fd[1]); }
};
LocalFrameBytes frame(std::uint64_t id, LocalFrameBytes body) {
  LocalFrameBytes result(12);
  const auto size = body.size() + 8;
  for(unsigned i = 0; i < 4; ++i) result[i] = static_cast<std::uint8_t>(size >> ((3 - i) * 8));
  for(unsigned i = 0; i < 8; ++i) result[4 + i] = static_cast<std::uint8_t>(id >> ((7 - i) * 8));
  result.insert(result.end(), body.begin(), body.end());
  return result;
}
void send_bytes(int fd, const LocalFrameBytes& value, std::size_t fragment = 65536) {
  std::size_t offset = 0;
  while(offset < value.size()) {
    const auto count = send(fd, value.data() + offset, std::min(fragment, value.size() - offset), 0);
    if(count < 0 && errno == EINTR) continue;
    CHECK(count > 0);
    offset += static_cast<std::size_t>(count);
  }
}
struct Input {
  int fd;
  std::vector<std::pair<std::uint64_t, LocalFrameBytes>> received;
  LocalReadOutcome result{LocalReadEnd::flow_failed};
  static void run(void* data) {
    auto& self = *static_cast<Input*>(data);
    self.result = serve_local_frames(self.fd, [&](std::uint64_t id, LocalFrameBytes bytes) {
      self.received.emplace_back(id, std::move(bytes));
    });
  }
};
void basic(std::vector<LocalFrameBytes> frames, LocalReadEnd end, std::size_t expected, std::size_t fragment = 65536) {
  Pair pair;
  Input input{pair.fd[0]};
  OwnerThread reader;
  CHECK(!reader.start(Input::run, &input));
  for(const auto& value : frames) send_bytes(pair.fd[1], value, fragment);
  CHECK(shutdown(pair.fd[1], SHUT_WR) == 0);
  reader.join();
  CHECK(input.result.started && input.result.end == end && input.received.size() == expected);
  CHECK(fcntl(pair.fd[0], F_GETFD) >= 0);
}
int main() {
  std::signal(SIGPIPE, SIG_IGN);
  alarm(25);
  CHECK(serve_local_frames(-1, {}).end == LocalReadEnd::duplicate_failed);
  basic({}, LocalReadEnd::peer_closed, 0);
  basic({frame(1, {1, 2, 3}), frame(3, {}), frame(9, {4, 5})}, LocalReadEnd::peer_closed, 3, 1);
  basic({{0, 0, 0}}, LocalReadEnd::peer_closed, 0);
  basic({{0, 0, 0, 12, 0, 0, 0}}, LocalReadEnd::peer_closed, 0);
  basic({{0, 0, 0, 7}}, LocalReadEnd::invalid_length, 0);
  basic({{0xff, 0xff, 0xff, 0xff}}, LocalReadEnd::invalid_length, 0);
  basic({frame(0, {})}, LocalReadEnd::nonmonotone_id, 0);
  basic({frame(2, {}), frame(2, {})}, LocalReadEnd::nonmonotone_id, 1);
  basic({frame(2, {}), frame(1, {})}, LocalReadEnd::nonmonotone_id, 1);
  {
    Pair pair;
    Input input{pair.fd[0]};
    OwnerThread reader;
    CHECK(!reader.start(Input::run, &input));
    const LocalFrameBytes large(1024 * 1024 - 8, 0x42);
    send_bytes(pair.fd[1], frame(1, large));
    for(unsigned i = 2; i <= 12000; ++i) send_bytes(pair.fd[1], frame(i, {static_cast<std::uint8_t>(i)}));
    CHECK(shutdown(pair.fd[1], SHUT_WR) == 0);
    reader.join();
    CHECK(input.result.end == LocalReadEnd::peer_closed && input.received.size() == 12000);
    CHECK(input.received[0].second == large);
    for(unsigned i = 1; i < input.received.size(); ++i) {
      CHECK(input.received[i].first == i + 1);
      CHECK(input.received[i].second == LocalFrameBytes{static_cast<std::uint8_t>(i + 1)});
    }
  }
}
