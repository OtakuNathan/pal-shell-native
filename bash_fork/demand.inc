// One preparation owns the template at a time. The reactor keeps serving
// running terminals while libuv prepares a fresh session and descriptor pair.
struct BashPool::Demand {
    uv_work_t work{};
    BashPool& pool;
    std::string cwd, directory, command;
    bool tty, limited;
    std::function<bool()> cancelled;
    Admission done;
    std::unique_ptr<Slot> slot;
    std::string error;

    static void prepare(uv_work_t* w) noexcept {
        auto& self = *static_cast<Demand*>(w->data);
        try {
            self.slot = std::make_unique<Slot>(self.pool, self.cwd, self.directory, self.tty, self.limited);
            char ready{};
            ssize_t count;
            do count = recv(self.slot->control.fd, &ready, 1, 0); while (count < 0 && errno == EINTR);
            if (count != 1 || ready != 'R' || !same_directory(self.cwd, self.slot->pid))
                self.error = "Bash job setup failed";
        } catch (const std::exception& e) {
            self.error = e.what();
        }
    }

    void publish(int status) {
        if (cancelled()) return done({}, {}, {});
        if (status || !slot || !error.empty())
            return done({}, {}, status ? uv_strerror(status) : error);
        // The command is delivered once, after the child owns its terminal.
        const auto size = command.size() + 1;
        if (send(slot->control.fd, command.c_str(), size, MSG_DONTWAIT | MSG_NOSIGNAL)
            != static_cast<ssize_t>(size))
            return done({}, {}, "Bash job admission failed");
        Child child{std::exchange(slot->pid, -1), std::exchange(slot->master.fd, -1),
                    std::exchange(slot->errors.fd, -1), std::exchange(slot->custody.fd, -1),
                    std::exchange(slot->job_fd.fd, -1), std::exchange(slot->parent_fd.fd, -1)};
        done(child, std::move(slot->files), {});
    }

    static void finish(uv_work_t* w, int status) {
        auto& pool = static_cast<Demand*>(w->data)->pool;
        auto* loop = w->loop;
        pool.publish_draining(loop);
        pool.requests_.front()->publish(status);
        pool.requests_.pop_front();
        pool.dispatch(loop);
    }
};

void BashPool::dispatch(uv_loop_t* loop) {
    while (!requests_.empty()) {
        auto& item = *requests_.front();
        item.work.data = &item;
        if (!item.cancelled()) {
            int code = uv_queue_work(loop, &item.work, Demand::prepare, Demand::finish);
            if (!code) return;
            item.publish(code);
        } else item.publish(UV_ECANCELED);
        requests_.pop_front();
    }
}

void BashPool::submit(uv_loop_t* loop, std::string cwd, std::string directory, std::string command, bool tty, bool limited,
                      std::function<bool()> cancelled, Admission done) {
    std::unique_ptr<Demand> job(new Demand{{}, *this, std::move(cwd), std::move(directory), std::move(command),
                                           tty, limited, std::move(cancelled), std::move(done), {}, {}});
    requests_.push_back(std::move(job));
    if (requests_.size() == 1) dispatch(loop);
}
