// One engine call running on its own thread, with progress and questions delivered on the UI thread.
#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "app/core/archive_model.hpp"
#include "app/ui/host.hpp"

namespace furl::app {

enum class JobKind : std::uint8_t { create, extract, test, add, remove };

struct JobPlan {
    JobKind kind = JobKind::create;
    fs::path archive;
    std::wstring subject;                  // what the headline names: "Harbour.furl", "12 files"
    std::vector<Input> inputs;             // create, add
    std::vector<std::wstring> remove;      // remove
    CreateOptions options;                 // create, add, remove
    std::shared_ptr<ArchiveModel> source;  // extract, test
    std::vector<std::uint32_t> which;      // extract: entry indexes, empty = everything
    fs::path destination;                  // extract
    std::wstring strip_prefix;             // extract
    Stripes stripes;                       // the roll to show
    // A small errand (open one file, change the archive): shown only if it takes a while, and when it is done
    // the app goes on by itself instead of presenting a result.
    bool quiet = false;
    std::wstring failure;  // the headline when a quiet one does not work
    std::function<void(const Result<Stats>&)> then;
    std::weak_ptr<ArchiveModel> wait_for;  // the archive file must be closed before it can be replaced
};

// A copy of the engine's Progress that outlives the callback.
struct JobNews {
    Phase phase = Phase::scanning;
    std::uint64_t bytes_total = 0, bytes_done = 0, bytes_packed = 0;
    std::uint32_t files_total = 0, files_done = 0;
    double seconds = 0;
    std::wstring current;
};

struct JobQuestion {
    fs::path destination;
    std::uint64_t existing_size = 0, existing_modified = 0;
    std::uint64_t incoming_size = 0, incoming_modified = 0;
};

class Job {
  public:
    struct Listener {
        std::function<void(const JobNews&)> news;
        std::function<void(const JobQuestion&)> question;  // reply with answer()
        std::function<void(Result<Stats>)> done;           // last call
    };
    Job(Host& host, JobPlan plan, Listener listener);
    ~Job();  // cancels and waits

    void cancel();
    [[nodiscard]] bool cancelled() const { return thread_.get_stop_token().stop_requested(); }
    void answer(Conflict choice, bool same_for_the_rest);
    [[nodiscard]] const JobPlan& plan() const { return plan_; }

  private:
    struct Shared;  // outlives the job while messages to the UI thread are under way
    Result<Stats> run(std::stop_token stop);
    void progress(const Progress& p);
    Conflict ask(const ConflictInfo& info, std::stop_token stop);

    Host& host_;
    JobPlan plan_;
    std::shared_ptr<Shared> shared_;
    std::jthread thread_;  // last: starts when everything else is ready
};

}  // namespace furl::app
