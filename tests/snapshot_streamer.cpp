#include "native/service/snapshot_streamer.hpp"
#include <cassert>
#include <cstdio>
#include <filesystem>

using namespace pal::shell;
namespace ss = service::snapshot_streamer;

int main() {
  // 1. UTF-8 incremental sanitizer across chunk boundaries + invalid/surrogate/overlong bytes
  {
    ss::Utf8Sanitizer san;
    std::string out;
    // Split 4-byte emoji U+1F600 (F0 9F 98 80) across two chunks
    const std::uint8_t part1[] = {'a', 0xF0, 0x9F};
    const std::uint8_t part2[] = {0x98, 0x80, 'b'};
    out += san.feed(part1, sizeof(part1));
    out += san.feed(part2, sizeof(part2));
    out += san.finish();
    assert(out == std::string("a\xF0\x9F\x98\x80"
                              "b"));

    // Invalid lead 0xFF, overlong 0xC0 0xAF, UTF-16 surrogate ED A0 80, truncated tail E2 82
    san.reset();
    out.clear();
    const std::uint8_t bad[] = {0xFF, 0xC0, 0xAF, 0xED, 0xA0, 0x80, 0xE2, 0x82};
    out += san.feed(bad, sizeof(bad));
    out += san.finish();
    // Expected U+FFFD count: 0xFF(1) + 0xC0(1) + 0xAF(1) + 0xED(1) + 0xA0(1) + 0x80(1) + truncated [E2 82](1) = 7 U+FFFDs
    std::string expected;
    for(int i = 0; i < 7; ++i) expected += "\xEF\xBF\xBD";
    assert(out == expected);
  }

  // 2. File-backed & inline streaming + exact span accounting
  {
    char tpl[] = "/tmp/pal-snap-XXXXXX";
    int fd = ::mkstemp(tpl);
    assert(fd >= 0);
    const std::string payload = "hello \xE4\xB8\x96\xE7\x95\x8C!";
    assert(::write(fd, payload.data(), payload.size()) == static_cast<ssize_t>(payload.size()));
    ::close(fd);

    ss::StreamSpec out_spec;
    out_spec.path = tpl;
    out_spec.start = 6; // skip "hello "
    out_spec.end = payload.size();

    ss::StreamSpec err_spec;
    err_spec.has_inline = true;
    err_spec.inline_bytes = "err";
    err_spec.start = 0;
    err_spec.end = 3;

    ss::Service streamer("HDR\n\n", std::move(out_spec), std::move(err_spec), 3); // tiny 3-byte chunks split UTF-8!
    std::string full;
    for(;;) {
      auto r = streamer.next_chunk();
      assert(r.code != 2);
      if(r.code == 1) break;
      full += r.bytes;
    }
    const std::string expected = "HDR\n\nstdout (from byte 6):\n\xE4\xB8\x96\xE7\x95\x8C!\nstderr:\nerr\n";
    assert(full == expected);
    auto spans = streamer.spans();
    assert(spans.size() == 2);
    assert(spans[0].label == "stdout (from byte 6)");
    assert(full.substr(spans[0].begin, spans[0].end - spans[0].begin) == "\xE4\xB8\x96\xE7\x95\x8C!");
    assert(spans[1].label == "stderr");
    assert(full.substr(spans[1].begin, spans[1].end - spans[1].begin) == "err");

    std::error_code ec;
    std::filesystem::remove(tpl, ec);
  }

  // 3. True non-blocking FF + libuv async_next_chunk on caller loop + symlink rejection
  {
    char tpl[] = "/tmp/pal-snap-async-XXXXXX";
    int fd = ::mkstemp(tpl);
    assert(fd >= 0);
    const std::string payload = "async \xE4\xB8\x96\xE7\x95\x8C";
    assert(::write(fd, payload.data(), payload.size()) == static_cast<ssize_t>(payload.size()));
    ::close(fd);

    uv_loop_t loop{};
    assert(uv_loop_init(&loop) == 0);
    {
      flux_foundry::uv_executor exec(std::nothrow, &loop, 64);
      assert(exec.error() == 0);
      ss::StreamSpec out_spec;
      out_spec.path = tpl;
      out_spec.start = 0;
      out_spec.end = payload.size();
      ss::Service streamer("AHDR\n", std::move(out_spec), {}, 4);
      std::string full;
      bool done = false;
      auto pump = [&](auto& self) -> void {
        streamer.async_next_chunk(&loop, &exec, [&](ss::ChunkReply r) {
          assert(r.code != 2);
          if(r.code == 1) {
            done = true;
            return;
          }
          full += r.bytes;
          self(self);
        });
      };
      pump(pump);
      while(!done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
      assert(done);
      assert(full == "AHDR\nstdout:\nasync \xE4\xB8\x96\xE7\x95\x8C\nstderr:\n\n");

      // Symlink must be refused by O_NOFOLLOW inside OutputChunkAwaitable!
      const std::string link_path = std::string(tpl) + ".sym";
      assert(::symlink(tpl, link_path.c_str()) == 0);
      ss::StreamSpec sym_spec;
      sym_spec.path = link_path;
      sym_spec.start = 0;
      sym_spec.end = 4;
      ss::Service sym_streamer("H", std::move(sym_spec), {});
      assert(sym_streamer.next_chunk().code == 0); // header
      assert(sym_streamer.next_chunk().code == 0); // heading
      auto sym_err = sym_streamer.next_chunk();
      assert(sym_err.code == 2);
      std::error_code ec2;
      std::filesystem::remove(link_path, ec2);

      exec.close();
      while(uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
    }
    assert(uv_loop_close(&loop) == 0);
    std::error_code ec;
    std::filesystem::remove(tpl, ec);
  }

  // 4. Error cases: bounds backwards & short file
  {
    ss::StreamSpec bad;
    bad.start = 10;
    bad.end = 5;
    ss::Service streamer("H", std::move(bad), {});
    assert(streamer.next_chunk().code == 0); // header
    auto err = streamer.next_chunk();
    assert(err.code == 2);
    assert(err.error.find("backwards") != std::string::npos);
  }
  return 0;
}
