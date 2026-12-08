#include "runtime.h"
#include "native/contract/local_command_adapter.hpp"
#include "local_wire_generated.h"
#include "native/contract/local_event_projection.hpp"
#ifdef PAL_SHELL_GENERATED_CLOCK
#include "native/io/local_reply_writer.hpp"
#include "native/io/local_frame_reader.hpp"
#endif

#include <cerrno>
#ifndef PAL_SHELL_GENERATED_CLOCK
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#endif
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

namespace {
using portal::pal_shell::Engine;
using portal::pal_shell::Event;
using EngineID = portal::pal_shell::id_t;

constexpr std::size_t frame_limit = 1024 * 1024;
constexpr std::size_t queue_limit = 8 * frame_limit;

#ifndef PAL_SHELL_GENERATED_CLOCK
bool transfer(int fd, std::uint8_t* bytes, std::size_t size, bool write) {
  while(size) {
    auto count = write ? ::send(fd, bytes, size, 0) : ::recv(fd, bytes, size, 0);
    if(count < 0 && errno == EINTR) continue;
    if(count <= 0) return false;
    bytes += count;
    size -= static_cast<std::size_t>(count);
  }
  return true;
}
#endif

w::bytes make_reply_frame(std::uint64_t id, w::bytes body) {
  if(body.empty() || body.size() > frame_limit - 8) return {};
  const auto length = body.size() + 8;
  w::bytes frame(12);
  for(unsigned i = 0; i < 4; ++i) frame[i] = static_cast<std::uint8_t>(length >> ((3 - i) * 8));
  for(unsigned i = 0; i < 8; ++i) frame[4 + i] = static_cast<std::uint8_t>(id >> ((7 - i) * 8));
  frame.insert(frame.end(), body.begin(), body.end());
  return frame;
}

#ifdef PAL_SHELL_GENERATED_CLOCK
class Replies {
  std::unique_ptr<pal::shell::io::LocalReplyWriter> writer_;

public:
  explicit Replies(std::unique_ptr<pal::shell::io::LocalReplyWriter> writer) : writer_(std::move(writer)) {}
  void stop() noexcept { writer_->stop(); }
  void send(std::uint64_t id, w::bytes body) {
    auto frame = make_reply_frame(id, std::move(body));
    if(frame.empty()) {
      stop();
      return;
    }
    writer_->enqueue(std::move(frame));
  }
};
#else
class Replies {
public:
  explicit Replies(int fd) : fd_(fd), writer_([this] { write(); }) {}
  ~Replies() {
    stop();
    writer_.join();
  }
  void stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopped_ = true;
    }
    ::shutdown(fd_, SHUT_RDWR);
    ready_.notify_one();
  }
  void send(std::uint64_t id, w::bytes body) {
    auto frame = make_reply_frame(id, std::move(body));
    if(frame.empty()) {
      stop();
      return;
    }
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if(stopped_) return;
      if(queued_ + frame.size() > queue_limit) {
        lock.unlock();
        stop();
        return;
      }
      queued_ += frame.size();
      queue_.push_back(std::move(frame));
    }
    ready_.notify_one();
  }

private:
  void write() {
    for(;;) {
      w::bytes frame;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        ready_.wait(lock, [&] { return stopped_ || !queue_.empty(); });
        if(stopped_) return;
        frame = std::move(queue_.front());
        queue_.pop_front();
        queued_ -= frame.size();
      }
      if(!transfer(fd_, frame.data(), frame.size(), true)) {
        stop();
        return;
      }
    }
  }
  int fd_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<w::bytes> queue_;
  std::size_t queued_ = 0;
  bool stopped_ = false;
  std::thread writer_;
};
#endif

}

int main(int argc, char** argv) {
  try {
    if(argc != 8) throw std::invalid_argument("local engine is started with a private inherited socket");
    int fd = std::stoi(argv[1]);
    const std::string epoch = argv[2];
    unsigned capacity = static_cast<unsigned>(std::stoul(argv[3]));
    EngineID first = std::stoull(argv[4]), end = std::stoull(argv[5]);
    const std::string output = argv[6];
    const std::string scope = argv[7];
    if(fd < 3 || epoch.size() != 32 || first == 0 || end <= first || end > (EngineID{1} << 48) || output.empty() || (scope != "role" && scope != "resident"))
      throw std::invalid_argument("invalid local engine launch context");
    if(fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) throw std::runtime_error("cannot protect control socket");
    std::signal(SIGPIPE, SIG_IGN);
#ifdef PAL_SHELL_GENERATED_CLOCK
    auto writer = pal::shell::io::LocalReplyWriter::create(fd, queue_limit);
    if(auto failure = std::get_if<pal::shell::io::LocalReplyWriter::InitFailure>(&writer)) {
      std::cerr << "pal-shell-local-worker: " << failure->diagnostic() << '\n';
      return 1;
    }
    Replies replies(std::move(std::get<std::unique_ptr<pal::shell::io::LocalReplyWriter>>(writer)));
#else
    Replies replies(fd);
#endif
    auto created = Engine::create(capacity, first, end, output);
    if(auto failure = std::get_if<portal::pal_shell::EngineInitFailure>(&created)) {
      std::cerr << "pal-shell-local-worker: " << failure->diagnostic() << '\n';
      return 1;
    }
    auto engine_owner = std::move(std::get<std::unique_ptr<Engine>>(created));
    pal::shell::contract::LocalCommandAdapter controller(lease::access::make_rw(*engine_owner));
    const auto bound = controller.bind([&](const Event& event) {
      try {
        w::bytes body;
        auto projected = pal::shell::contract::project_local_event(lease::access::make_ro(event));
        auto* record = std::get_if<LocalEvent>(&projected);
        if(!record || w::encode_into<w::record<LocalEvent>>(*record, body) != w::errc::ok) replies.stop();
        else replies.send(0, std::move(body));
      } catch(...) { replies.stop(); }
    });
    if(bound != portal::pal_shell::EngineBindOutcome::bound) return 1;
    rpc::router router;
    router.define<LocalRpcHello>([&] { return LocalHello{static_cast<EngineID>(::getpid()), epoch, PAL_SHELL_VERSION}; });
    router.define<LocalRpcSubmit>([&](LocalCommand command) {
      // Remaining STL/codec allocation boundary; business refusal is typed.
      try {
        return controller.submit(std::move(command));
      } catch(const std::exception& error) { return std::string(error.what()).substr(0, 8192); }
    });
#ifdef PAL_SHELL_GENERATED_CLOCK
    const auto input = pal::shell::io::serve_local_frames(fd, [&](std::uint64_t id, w::bytes frame) {
      w::bytes response;
      router.dispatch_into(std::move(frame), response);
      replies.send(id, std::move(response));
    });
    if(!input.started || input.end == pal::shell::io::LocalReadEnd::allocation_failed || input.end == pal::shell::io::LocalReadEnd::handler_failed ||
       input.end == pal::shell::io::LocalReadEnd::flow_failed) {
      replies.stop();
      (void)controller.close();
      std::cerr << "pal-shell-local-worker: input owner failed, stage " << static_cast<int>(input.end) << ", code " << input.code << '\n';
      return 1;
    }
#else
    std::uint64_t last = 0;
    for(;;) {
      std::uint8_t header[4];
      if(!transfer(fd, header, sizeof(header), false)) break;
      std::size_t length = 0;
      for(auto byte : header) length = (length << 8) | byte;
      if(length < 8 || length > frame_limit) break;
      w::bytes frame(length);
      if(!transfer(fd, frame.data(), length, false)) break;
      std::uint64_t id = 0;
      for(unsigned i = 0; i < 8; ++i) id = (id << 8) | frame[i];
      if(id <= last) break;
      last = id;
      w::bytes response;
      router.dispatch_into(w::bytes(frame.begin() + 8, frame.end()), response);
      replies.send(id, std::move(response));
    }
#endif
    replies.stop();
    return controller.close() == portal::pal_shell::EngineCloseOutcome::closed ? 0 : 1;
  } catch(const std::exception& error) {
    std::cerr << "pal-shell-local-worker: " << error.what() << '\n';
    return 1;
  }
}
