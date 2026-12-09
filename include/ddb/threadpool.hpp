#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace ddb {

// Fixed pool running morsel-driven parallel loops: idle workers grab the next morsel.
class ThreadPool {
public:
    explicit ThreadPool(unsigned n) {
        for (unsigned i = 1; i < n; ++i) workers_.emplace_back([this, i] { run(i); });
    }
    ~ThreadPool() {
        { std::lock_guard<std::mutex> l(mu_); stop_ = true; }
        cv_.notify_all();
        for (auto& w : workers_) w.join();
    }
    unsigned size() const { return static_cast<unsigned>(workers_.size()) + 1; }

    // Calls fn(task, worker) for task in [0, tasks). Blocks until all complete.
    void parallel_for(size_t tasks, const std::function<void(size_t, unsigned)>& fn) {
        std::lock_guard<std::mutex> one_job(job_mu_);  // concurrent callers take turns
        {
            std::lock_guard<std::mutex> l(mu_);
            fn_ = &fn;
            tasks_ = tasks;
            next_ = 0;
            active_ = workers_.size();
            error_ = nullptr;
            ++generation_;
        }
        cv_.notify_all();
        drain(0);
        std::unique_lock<std::mutex> l(mu_);
        done_.wait(l, [this] { return active_ == 0; });
        if (error_) std::rethrow_exception(error_);
    }

private:
    void drain(unsigned worker) {
        try {
            for (size_t t; (t = next_.fetch_add(1)) < tasks_;) (*fn_)(t, worker);
        } catch (...) {
            std::lock_guard<std::mutex> l(mu_);
            error_ = std::current_exception();
        }
    }
    void run(unsigned worker) {
        uint64_t seen = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> l(mu_);
                cv_.wait(l, [&] { return stop_ || generation_ != seen; });
                if (stop_) return;
                seen = generation_;
            }
            drain(worker);
            std::lock_guard<std::mutex> l(mu_);
            if (--active_ == 0) done_.notify_all();
        }
    }
    std::vector<std::thread> workers_;
    std::mutex mu_, job_mu_;
    std::condition_variable cv_, done_;
    const std::function<void(size_t, unsigned)>* fn_ = nullptr;
    size_t tasks_ = 0, active_ = 0;
    std::atomic<size_t> next_{0};
    uint64_t generation_ = 0;
    bool stop_ = false;
    std::exception_ptr error_;
};

}  // namespace ddb
