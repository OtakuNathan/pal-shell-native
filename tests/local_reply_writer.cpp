// Passive socketpair fixture; neither endpoint accepts or runs commands.
#include "native/io/local_reply_writer.hpp"
#include <algorithm>
#include <array>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <thread>

using Writer = pal::shell::io::LocalReplyWriter;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "reply writer fixture line %d: %s\n", __LINE__, #x);                                                                                \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)

struct Pair {
  int fd[2];
  Pair() {
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    int size = 4096;
    CHECK(setsockopt(fd[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0);
  }
  ~Pair() {
    ::close(fd[0]);
    ::close(fd[1]);
  }
  Pair(const Pair&) = delete;
  Pair& operator=(const Pair&) = delete;
};

bool can_read(int fd) {
  pollfd item{fd, POLLIN, 0};
  int rc;
  do { rc = ::poll(&item, 1, 5000); } while(rc < 0 && errno == EINTR);
  return rc > 0;
}
Writer::Frame read_exact(int fd, std::size_t size) {
  Writer::Frame result(size);
  std::size_t offset = 0;
  while(offset < size) {
    CHECK(can_read(fd));
    auto n = ::recv(fd, result.data() + offset, std::min<std::size_t>(1231, size - offset), 0);
    if(n < 0 && errno == EINTR) continue;
    CHECK(n > 0);
    offset += static_cast<std::size_t>(n);
  }
  return result;
}

int main() {
  std::signal(SIGPIPE, SIG_IGN);
  auto invalid = Writer::create(-1, 1024);
  CHECK(std::holds_alternative<Writer::InitFailure>(invalid));
  CHECK(std::get<Writer::InitFailure>(invalid).stage == Writer::InitStage::poll);

  {
    Pair pair;
    auto created = Writer::create(pair.fd[0], 512 * 1024);
    CHECK(std::holds_alternative<std::unique_ptr<Writer>>(created));
    auto& writer = *std::get<std::unique_ptr<Writer>>(created);
    Writer::Frame expected;
    for(unsigned i = 1; i <= 4; ++i) {
      Writer::Frame frame(48 * 1024, static_cast<std::uint8_t>(i));
      expected.insert(expected.end(), frame.begin(), frame.end());
      writer.enqueue(std::move(frame));
    }
    CHECK(read_exact(pair.fd[1], expected.size()) == expected);
    writer.stop();
    writer.stop();
    std::uint8_t b;
    CHECK(can_read(pair.fd[1]) && ::recv(pair.fd[1], &b, 1, 0) == 0);
  }

  {
    Pair pair;
    constexpr unsigned limit = 64 * 1024;
    auto created = Writer::create(pair.fd[0], limit);
    CHECK(std::holds_alternative<std::unique_ptr<Writer>>(created));
    auto& writer = *std::get<std::unique_ptr<Writer>>(created);
    writer.enqueue(Writer::Frame(limit, 1));
    CHECK(can_read(pair.fd[1]));             // active frame has started, peer still stalled
    writer.enqueue(Writer::Frame(limit, 2)); // exactly fits queued byte budget
    writer.enqueue(Writer::Frame(1, 3));     // overflow -> connection failure
    std::size_t total = 0;
    std::array<std::uint8_t, 4096> data{};
    for(;;) {
      CHECK(can_read(pair.fd[1]));
      auto n = ::recv(pair.fd[1], data.data(), data.size(), 0);
      if(n == 0) break;
      CHECK(n > 0);
      for(int i = 0; i < n; ++i) CHECK(data[i] == 1);
      total += static_cast<std::size_t>(n);
    }
    CHECK(total > 0 && total < limit);
  }

  {
    Pair pair;
    auto created = Writer::create(pair.fd[0], 1024 * 1024);
    CHECK(std::holds_alternative<std::unique_ptr<Writer>>(created));
    auto& writer = *std::get<std::unique_ptr<Writer>>(created);
    constexpr unsigned lanes = 4, frames = 60, frame_size = 512;
    std::array<std::thread, lanes> producers;
    for(unsigned i = 0; i < lanes; ++i) {
      producers[i] = std::thread([&, i] {
        for(unsigned j = 0; j < frames; ++j) writer.enqueue(Writer::Frame(frame_size, static_cast<std::uint8_t>(i * frames + j)));
      });
    }
    for(auto& producer : producers) producer.join();
    auto bytes = read_exact(pair.fd[1], lanes * frames * frame_size);
    std::array<unsigned, lanes> position{};
    for(std::size_t offset = 0; offset < bytes.size(); offset += frame_size) {
      auto val = bytes[offset];
      auto lane = val / frames;
      CHECK(lane < lanes && val % frames == position[lane]++);
      for(unsigned j = 0; j < frame_size; ++j) CHECK(bytes[offset + j] == val);
    }
    for(auto count : position) CHECK(count == frames);
  }

  // A continuously reading peer exercises FF's empty-to-nonempty wake
  // edge as publishers overlap the consumer. No command frames are involved.
  for(unsigned round = 0; round < 8; ++round) {
    Pair pair;
    auto created = Writer::create(pair.fd[0], 128 * 1024);
    CHECK(std::holds_alternative<std::unique_ptr<Writer>>(created));
    auto& writer = *std::get<std::unique_ptr<Writer>>(created);
    constexpr unsigned lanes = 4, frames = 50, frame_size = 32;
    std::latch launch{1};
    std::array<std::thread, lanes> producers;
    for(unsigned i = 0; i < lanes; ++i) {
      producers[i] = std::thread([&, i] {
        launch.wait();
        for(unsigned j = 0; j < frames; ++j) {
          writer.enqueue(Writer::Frame(frame_size, static_cast<std::uint8_t>(i * frames + j)));
          std::this_thread::yield();
        }
      });
    }
    launch.count_down();
    auto bytes = read_exact(pair.fd[1], lanes * frames * frame_size);
    for(auto& producer : producers) producer.join();
    std::array<unsigned, lanes> positions{};
    for(std::size_t offset = 0; offset < bytes.size(); offset += frame_size) {
      const auto value = bytes[offset];
      const auto lane = value / frames;
      CHECK(lane < lanes && value % frames == positions[lane]++);
      for(unsigned j = 0; j < frame_size; ++j) CHECK(bytes[offset + j] == value);
    }
    for(auto position : positions) CHECK(position == frames);
  }

  // Stop may race the outstanding passive publishers. The external caller
  // joins them before destroying the writer, which then reclaims its suffix.
  for(unsigned round = 0; round < 8; ++round) {
    Pair pair;
    auto created = Writer::create(pair.fd[0], 128 * 1024);
    CHECK(std::holds_alternative<std::unique_ptr<Writer>>(created));
    auto& writer = *std::get<std::unique_ptr<Writer>>(created);
    std::latch race{1};
    std::array<std::thread, 4> producers;
    for(auto& producer : producers) {
      producer = std::thread([&] {
        race.wait();
        for(unsigned i = 0; i < 100; ++i) writer.enqueue(Writer::Frame(64, 11));
      });
    }
    std::thread closer([&] {
      race.wait();
      writer.stop();
    });
    race.count_down();
    for(auto& producer : producers) producer.join();
    closer.join();
  }

  {
    Pair pair;
    auto created = Writer::create(pair.fd[0], 128 * 1024);
    CHECK(std::holds_alternative<std::unique_ptr<Writer>>(created));
    auto& writer = *std::get<std::unique_ptr<Writer>>(created);
    CHECK(::shutdown(pair.fd[1], SHUT_RDWR) == 0);
    writer.enqueue(Writer::Frame(64 * 1024, 42));
    // Destruction joins the writer even if the peer failed before delivery.
  }
}
