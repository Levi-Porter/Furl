#include "app/core/job.hpp"

#include <condition_variable>

namespace furl::app {

struct Job::Shared {
    Listener listener;  // touched on the UI thread only; emptied when the job goes away
    std::mutex mutex;
    JobNews news;
    bool news_posted = false;
    std::condition_variable_any answered;
    std::optional<Conflict> answer, always;
};

Job::Job(Host& host, JobPlan plan, Listener listener)
    : host_(host), plan_(std::move(plan)), shared_(std::make_shared<Shared>()) {
    shared_->listener = std::move(listener);
    thread_ = std::jthread([this](std::stop_token stop) {
        auto result = std::make_shared<Result<Stats>>(run(stop));
        host_.post([shared = shared_, result] {
            if (const auto done = shared->listener.done) done(std::move(*result));
        });
    });
}

Job::~Job() {
    shared_->listener = {};
    cancel();
    // jthread joins here; the engine returns soon after a cancel
}

void Job::cancel() {
    thread_.request_stop();
    shared_->answered.notify_all();
}

void Job::answer(Conflict choice, bool same_for_the_rest) {
    {
        const std::lock_guard lock(shared_->mutex);
        shared_->answer = choice;
        if (same_for_the_rest) shared_->always = choice;
    }
    shared_->answered.notify_all();
}

void Job::progress(const Progress& p) {
    {
        const std::lock_guard lock(shared_->mutex);
        auto& n = shared_->news;
        n.phase = p.phase, n.bytes_total = p.bytes_total, n.bytes_done = p.bytes_done,
        n.bytes_packed = p.bytes_packed;
        n.files_total = p.files_total, n.files_done = p.files_done, n.seconds = p.seconds;
        n.current.assign(p.current);
        // At most one message is in the queue; it picks up the newest numbers when it arrives.
        if (std::exchange(shared_->news_posted, true)) return;
    }
    host_.post([shared = shared_] {
        JobNews news;
        {
            const std::lock_guard lock(shared->mutex);
            news = shared->news;
            shared->news_posted = false;
        }
        if (const auto tell = shared->listener.news) tell(news);
    });
}

Conflict Job::ask(const ConflictInfo& info, std::stop_token stop) {
    std::unique_lock lock(shared_->mutex);
    if (shared_->always) return *shared_->always;
    shared_->answer.reset();
    JobQuestion q{info.destination, info.existing_size, info.existing_modified,
                  info.incoming ? info.incoming->size : 0, info.incoming ? info.incoming->modified : 0};
    host_.post([shared = shared_, q = std::move(q)] {
        if (const auto tell = shared->listener.question) tell(q);
    });
    const bool got = shared_->answered.wait(lock, stop, [this] { return shared_->answer.has_value(); });
    return got ? *shared_->answer : Conflict::abort;
}

Result<Stats> Job::run(std::stop_token stop) {
    const ProgressFn on_progress = [this](const Progress& p) { progress(p); };
    // A listing that is still running may hold the old archive for a moment longer.
    for (int waited = 0; !plan_.wait_for.expired(); ++waited) {
        if (stop.stop_requested()) return std::unexpected(Error{Errc::cancelled, {}, {}, 0});
        if (waited > 5000)
            return std::unexpected(Error{Errc::access_denied, L"The archive is still being read.",
                                         plan_.archive, ERROR_SHARING_VIOLATION});
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    switch (plan_.kind) {
        case JobKind::create:
            return create(plan_.archive, plan_.inputs, plan_.options, on_progress, stop);
        case JobKind::add:
            return update(plan_.archive, {.add = plan_.inputs, .remove = {}, .comment = {}}, plan_.options,
                          on_progress, stop);
        case JobKind::remove:
            return update(plan_.archive, {.add = {}, .remove = plan_.remove, .comment = {}}, plan_.options,
                          on_progress, stop);
        case JobKind::test:
            return plan_.source->archive().test(on_progress, stop);
        case JobKind::extract:
            break;
    }
    ExtractOptions options;
    options.threads = plan_.options.threads;
    options.strip_prefix = plan_.strip_prefix;
    options.on_conflict = [this, stop](const ConflictInfo& info) { return ask(info, stop); };
    return plan_.source->archive().extract(plan_.which, plan_.destination, options, on_progress, stop);
}

}  // namespace furl::app
