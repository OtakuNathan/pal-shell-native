#pragma once

#if defined(__linux__) || defined(PAL_FORK_IMAGE)
#include "output_files.h"
#include "process_posix.h"
#include <uv.h>
#include <array>
#include <memory>
#ifdef PAL_FORK_IMAGE
#include <deque>
#include <vector>
#include <functional>
#endif
#include <string>

namespace portal::pal_shell {
// The local reactor owns the pool. A slot is transferred exactly once; only
// the session owns cancellation and receipt consumption after submission.
class BashPool {
#ifdef PAL_FORK_IMAGE
#ifdef __APPLE__
    std::string root_;
#endif
    struct Template;
    std::unique_ptr<Template> source_;
    std::vector<std::unique_ptr<Template>> draining_, retired_;
    uv_timer_t reap_timer_{};
    void publish_draining(uv_loop_t*);
    void drain_source();
    struct Demand;
    std::deque<std::unique_ptr<Demand>> requests_;
    void dispatch(uv_loop_t*);
#endif
    struct Slot;
    struct Fill;
    std::array<std::unique_ptr<Slot>, 4> slots_;
    unsigned capacity_, pending_ = 0;
public:
    explicit BashPool(unsigned capacity);
    ~BashPool();
#ifdef PAL_FORK_IMAGE
    static constexpr unsigned demand = 5;
    static bool compatible();
    void close_monitor();
    bool on_demand() const { return capacity_ == demand; }
    using Admission = std::function<void(Child, std::unique_ptr<OutputFiles>, std::string)>;
    void submit(uv_loop_t*, std::string cwd, std::string directory, std::string command, bool tty, bool limited,
                std::function<bool()> cancelled, Admission);
#endif
    bool eligible(const std::string& shell, const std::string& cwd, const std::string& command) const;
    Child take(const std::string& shell, const std::string& cwd, const std::string& command,
               std::unique_ptr<OutputFiles>& files);
    void replenish(uv_loop_t*, const std::string& cwd, const std::string& directory) noexcept;
};
}
#endif
