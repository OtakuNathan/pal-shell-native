#include "native/service/file_logical_lane.hpp"
#include <poll.h>
#include <sys/socket.h>
#include <fstream>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
namespace execution = pal::native_v1::execution;
namespace async_file = execution::file_execution;
namespace registry = execution::file_registry;
namespace mutation = execution::file_mutation;
namespace logical = execution::logical;
using pal::shell::service::FileLogicalLane;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "file execution %d: %s\n", __LINE__, #x);                                                                                           \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
struct Pending {
  FileLogicalLane* lane;
  int fd;
  async_file::Ticket ticket;
  Pending(FileLogicalLane& owner, async_file::Request request) : lane(&owner) {
    int pair[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) == 0);
    fd = pair[0];
    request.notice_fd = pair[1];
    auto result = lane->file_registry_submit(std::move(request));
    ::close(pair[1]);
    CHECK(result.code == logical::Code::ok);
    ticket = result.task;
  }
  Pending(Pending const&) = delete;
  ~Pending() {
    if(fd >= 0) ::close(fd);
  }
  unsigned char wake() {
    pollfd wait{fd, POLLIN, 0};
    CHECK(::poll(&wait, 1, 10000) == 1);
    unsigned char byte = 0;
    CHECK(::recv(fd, &byte, 1, MSG_DONTWAIT) == 1);
    return byte;
  }
  async_file::Output take() {
    CHECK(wake() == 1);
    auto result = lane->file_registry_take(ticket);
    CHECK(result.code == logical::Code::ok);
    return std::move(result.value);
  }
  void feedback(std::uint64_t kind = 0, std::uint64_t helper_kind = 0, bool synced = false) {
    auto result = lane->file_registry_feedback({ticket, kind, {}, helper_kind, synced});
    CHECK(result.code == logical::Code::ok && result.value);
  }
  void done() {
    feedback();
    auto result = take();
    CHECK(result.code == logical::Code::ok && result.policy == registry::Error::none);
    ::close(std::exchange(fd, -1));
  }
};
static void sync(FileLogicalLane& lane, std::string scope) {
  auto result = lane.file_registry_call<logical::Receipt<registry::Error>>(
      [scope = std::move(scope)](auto& authority, auto& pool) { return authority.sync(pool, {scope, 1, "input", {}, {}, false, {}}); });
  CHECK(result.code == logical::Code::ok && result.value == registry::Error::none);
}
static async_file::Request write(std::filesystem::path root, std::string scope, std::string op, bool helper = false) {
  auto path = (root / op).string();
  async_file::Request result;
  result.begin = {scope, 1, op, "write"};
  result.helper = helper;
  result.mutation = mutation::Request{
      {}, {{scope, path, std::string(64, '0')}, {}}, {{path}, 0}, {0, path, {}, {"native content\n"}}, {{path}, {(root / "locks").string()}, 2, {}, {}, false}};
  return result;
}
static void applied(async_file::Output const& output) {
  CHECK(output.code == logical::Code::ok && output.policy == registry::Error::none);
  auto const& value = std::get<mutation::Result>(output.value);
  CHECK(value.context && value.context->effect.applied && value.context->effect.directory_synced);
}
int main() {
  uv_fs_t temporary{};
  auto pattern = (std::filesystem::temp_directory_path() / "pal-async-file-XXXXXX").string();
  CHECK(uv_fs_mkdtemp(nullptr, &temporary, pattern.c_str(), nullptr) == 0);
  std::filesystem::path root(temporary.path);
  uv_fs_req_cleanup(&temporary);
  FileLogicalLane lane;
  CHECK(lane.status() == logical::Code::ok);
  sync(lane, "a");
  sync(lane, "b");
  {
    Pending first(lane, write(root, "a", "first"));
    auto output = first.take();
    applied(output);
    Pending queued(lane, write(root, "a", "queued"));
    Pending independent(lane, write(root, "b", "independent"));
    auto other = independent.take();
    applied(other);
    // The original scope is still running until the actual metadata ACK.
    // Its queued operation is already indexed by its FF cancellation control.
    auto cancelled = lane.file_registry_cancel({"a", "queued"});
    CHECK(cancelled.code == logical::Code::ok && cancelled.value);
    auto refused = queued.take();
    CHECK(std::get<mutation::Result>(refused.value).cancellation != execution::file_cancellation::Kind::none);
    CHECK(!std::filesystem::exists(root / "queued"));
    queued.done();
    independent.done();
    first.done();
  }
  {
    Pending helper(lane, write(root, "a", "helper", true));
    auto prepared = helper.take();
    CHECK(prepared.code == logical::Code::ok && std::get<mutation::Prepared>(prepared.value).intent);
    helper.feedback(1);
    auto claim = helper.take();
    CHECK(std::get<mutation::Claimed>(claim.value).accepted);
    // Host callback fixture: the production bridge calls the existing cold
    // helper here and returns its physical receipt to this same FF control.
    {
      std::ofstream file(root / "helper");
      file << "native content\n";
    }
    helper.feedback(2, 0, true);
    auto result = helper.take();
    applied(result);
    auto retained =
        lane.file_registry_call<logical::Receipt<std::optional<registry::Effect>>>([](auto& authority, auto&) { return authority.effect({"a", "helper"}); });
    CHECK(retained.code == logical::Code::ok && retained.value && retained.value->physical.applied);
    helper.done();
  }
  for(unsigned i = 0; i < 8; ++i) {
    auto operation = "helper-eof-" + std::to_string(i);
    Pending helper(lane, write(root, "a", operation, true));
    auto prepared = helper.take();
    CHECK(std::get<mutation::Prepared>(prepared.value).intent);
    helper.feedback(1);
    CHECK(std::get<mutation::Claimed>(helper.take().value).accepted);
    {
      std::ofstream file(root / operation);
      file << "native content\n";
    }
    helper.feedback(2, 0, true);
    // EOF races accepted receipt ingestion, without consuming its response.
    ::close(std::exchange(helper.fd, -1));
    Pending following(lane, write(root, "a", "following-" + operation));
    auto result = following.take();
    applied(result);
    following.done();
    auto retained = lane.file_registry_call<logical::Receipt<std::optional<registry::Effect>>>(
        [operation](auto& authority, auto&) { return authority.effect({"a", operation}); });
    CHECK(retained.code == logical::Code::ok && retained.value && retained.value->physical.applied && retained.value->physical.directory_synced);
  }
  {
    Pending abandoned(lane, write(root, "a", "abandoned"));
    auto result = abandoned.take();
    applied(result);
    // No receipt feedback: EOF must retire the scope after retaining facts.
  }
  {
    Pending following(lane, write(root, "a", "after-abandon"));
    auto result = following.take();
    applied(result);
    following.done();
  }
  {
    Pending abandoned(lane, write(root, "a", "stop-ready"));
    auto result = abandoned.take();
    applied(result);
    CHECK(lane.close() == logical::Code::ok);
    CHECK(lane.file_registry_take(abandoned.ticket).code == logical::Code::closed);
  }
  CHECK(lane.close() == logical::Code::ok);
  {
    FileLogicalLane full;
    sync(full, "full");
    async_file::Request invalid;
    invalid.kind = 99;
    CHECK(full.file_registry_submit(std::move(invalid)).code == logical::Code::invalid);
    std::vector<std::unique_ptr<Pending>> held;
    for(unsigned i = 0; i < async_file::work_capacity; ++i) {
      async_file::Request request;
      request.begin = {"full", 1, "credit-" + std::to_string(i), "write"};
      held.emplace_back(std::make_unique<Pending>(full, std::move(request)));
    }
    CHECK(full.file_registry_submit({}).code == logical::Code::full);
    async_file::Request request;
    request.kind = 2;
    Pending close(full, std::move(request));
    held.clear();
    auto result = close.take();
    CHECK(result.code == logical::Code::ok && result.policy == registry::Error::none);
    close.done();
    CHECK(full.close() == logical::Code::ok);
  }
  std::filesystem::remove_all(root);
  std::puts("file execution: independent scopes, queued FF cancellation, helper receipts, EOF and close passed");
}
