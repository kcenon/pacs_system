// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file thread_pool_adapter.cpp
 * @brief Implementation of thread_pool_adapter
 *
 * @see Issue #405 - Replace Singleton Pattern with Dependency Injection
 */

#include <kcenon/pacs/integration/thread_pool_adapter.h>

#include <kcenon/thread/core/job.h>
#include <kcenon/thread/core/thread_pool.h>
#include <kcenon/thread/core/thread_worker.h>
#include <kcenon/thread/interfaces/thread_context.h>

#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace kcenon::pacs::integration {

namespace {

template <typename Fn>
class inline_callable_job final : public kcenon::thread::job {
public:
    explicit inline_callable_job(Fn fn, const std::string& name = "job")
        : kcenon::thread::job(name), fn_(std::move(fn)) {}

    [[nodiscard]] auto do_work() -> kcenon::common::VoidResult override {
        return fn_();
    }

private:
    Fn fn_;
};

template <typename Fn>
[[nodiscard]] auto make_adapter_job(Fn&& fn, const std::string& name)
    -> std::unique_ptr<kcenon::thread::job> {
    return std::make_unique<inline_callable_job<std::decay_t<Fn>>>(
        std::forward<Fn>(fn), name);
}

}  // namespace

// =============================================================================
// Constructors & Destructor
// =============================================================================

thread_pool_adapter::thread_pool_adapter(const thread_pool_config& config)
    : config_(config) {
    // Validate configuration
    if (config_.min_threads == 0) {
        config_.min_threads = 1;
    }
    if (config_.max_threads < config_.min_threads) {
        config_.max_threads = config_.min_threads;
    }

    // Create the pool
    kcenon::thread::thread_context context;
    pool_ = std::make_shared<kcenon::thread::thread_pool>(config_.pool_name, context);
}

thread_pool_adapter::thread_pool_adapter(
    std::shared_ptr<kcenon::thread::thread_pool> pool)
    : pool_(std::move(pool)), initialized_(true) {
    if (!pool_) {
        throw std::invalid_argument("Thread pool cannot be null");
    }
}

thread_pool_adapter::~thread_pool_adapter() {
    shutdown(true);
}

// =============================================================================
// Lifecycle Management
// =============================================================================

auto thread_pool_adapter::start() -> bool {
    // start_stop_mutex_ serializes start() and shutdown(). mutex_ is not held
    // across the thread_pool calls below, which take the pool's worker lock
    // (see shutdown())
    std::lock_guard<std::mutex> start_stop_lock(start_stop_mutex_);

    std::shared_ptr<kcenon::thread::thread_pool> pool;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (initialized_ && pool_ && pool_->is_running()) {
            return true;  // Already running
        }

        // Create pool if not exists
        if (!pool_) {
            kcenon::thread::thread_context context;
            pool_ = std::make_shared<kcenon::thread::thread_pool>(config_.pool_name, context);
        }

        // Take the pool out while it starts: restarting a stopped pool
        // replaces its job queue, which thread_pool::enqueue() reads without
        // a lock, so submit_internal() must not reach the pool meanwhile
        pool = std::move(pool_);
    }

    // Create worker threads
    std::vector<std::unique_ptr<kcenon::thread::thread_worker>> workers;
    workers.reserve(config_.min_threads);

    kcenon::thread::thread_context context;
    for (std::size_t i = 0; i < config_.min_threads; ++i) {
        workers.push_back(std::make_unique<kcenon::thread::thread_worker>(false, context));
    }

    // Enqueue workers
    auto enqueue_result = pool->enqueue_batch(std::move(workers));

    // Start the pool
    bool started = false;
    if (enqueue_result.is_ok()) {
        started = pool->start().is_ok();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    pool_ = std::move(pool);
    if (started) {
        initialized_ = true;
    }
    return started;
}

auto thread_pool_adapter::is_running() const noexcept -> bool {
    std::lock_guard<std::mutex> lock(mutex_);
    return pool_ && pool_->is_running();
}

void thread_pool_adapter::shutdown(bool wait_for_completion) {
    // Stop the pool without holding mutex_. thread_pool::stop() holds the
    // pool's worker lock while it takes each worker's lifecycle lock and
    // joins it, a worker holds its lifecycle lock while it runs a job, and a
    // job that submits to this adapter takes mutex_ in is_running(); holding
    // mutex_ here inverts that order (#1253)
    std::lock_guard<std::mutex> start_stop_lock(start_stop_mutex_);

    std::shared_ptr<kcenon::thread::thread_pool> pool;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pool = pool_;
        initialized_ = false;
    }

    if (pool) {
        pool->stop(!wait_for_completion);
    }
}

// =============================================================================
// Task Submission
// =============================================================================

auto thread_pool_adapter::submit(std::function<void()> task)
    -> std::future<void> {
    auto promise = std::make_shared<std::promise<void>>();
    auto future = promise->get_future();

    submit_internal(
        [task = std::move(task), promise]() mutable {
            try {
                task();
                promise->set_value();
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        },
        job_priority::normal);

    return future;
}

auto thread_pool_adapter::submit_with_priority(
    job_priority priority,
    std::function<void()> task) -> std::future<void> {
    auto promise = std::make_shared<std::promise<void>>();
    auto future = promise->get_future();

    submit_internal(
        [task = std::move(task), promise]() mutable {
            try {
                task();
                promise->set_value();
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        },
        priority);

    return future;
}

void thread_pool_adapter::submit_fire_and_forget(std::function<void()> task) {
    submit_internal(std::move(task), job_priority::low);
}

void thread_pool_adapter::submit_internal(
    std::function<void()> task,
    job_priority /*priority*/) {
    // Ensure pool is started
    if (!is_running()) {
        if (!start()) {
            throw std::runtime_error("Failed to start thread pool");
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (pool_) {
        // Use inline_callable_job (via kcenon::thread::job) for single-allocation
        // submission compatible with both v1.0.0 and newer thread_system.
        // Note: Priority is not currently used as the base thread_pool
        // doesn't support it. For future implementation, consider using
        // typed_thread_pool or a priority queue wrapper.
        try {
            auto job = make_adapter_job(
                [task = std::move(task)]() -> kcenon::common::VoidResult {
                    task();
                    return kcenon::common::ok();
                },
                "pacs_pool_task");

            auto result = pool_->enqueue(std::move(job));
            if (result.is_err()) {
                throw std::runtime_error("Failed to enqueue task to thread pool");
            }
        } catch (const std::exception&) {
            throw std::runtime_error("Failed to enqueue task to thread pool");
        }
    } else {
        // The pool stopped after the check above and start() is restarting
        // it; enqueueing into the stopped pool would fail the same way
        throw std::runtime_error("Failed to enqueue task to thread pool");
    }
}

// =============================================================================
// Statistics
// =============================================================================

auto thread_pool_adapter::get_thread_count() const -> std::size_t {
    std::lock_guard<std::mutex> lock(mutex_);
    // Return configured thread count if pool is initialized
    // This reflects the expected worker count rather than transient active state
    return initialized_ ? config_.min_threads : 0;
}

auto thread_pool_adapter::get_pending_task_count() const -> std::size_t {
    std::lock_guard<std::mutex> lock(mutex_);
    return pool_ ? pool_->get_pending_task_count() : 0;
}

auto thread_pool_adapter::get_idle_worker_count() const -> std::size_t {
    // thread_pool::get_idle_worker_count() takes the pool's worker lock, so
    // call it without holding mutex_ (see shutdown())
    auto pool = get_underlying_pool();
    return pool ? pool->get_idle_worker_count() : 0;
}

// =============================================================================
// Adapter-specific Methods
// =============================================================================

auto thread_pool_adapter::get_underlying_pool() const
    -> std::shared_ptr<kcenon::thread::thread_pool> {
    std::lock_guard<std::mutex> lock(mutex_);
    return pool_;
}

auto thread_pool_adapter::get_config() const noexcept -> const thread_pool_config& {
    return config_;
}

}  // namespace kcenon::pacs::integration
