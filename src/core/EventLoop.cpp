#include "core/EventLoop.h"
#include <cstdio>
#include <stdexcept>
#include <system_error>

#include <pthread.h>
#include <sched.h>
#include <sys/prctl.h>
#include <unistd.h>

namespace aegon::core {

thread_local EventLoop* t_current_loop{nullptr};

EventLoop* EventLoop::current() noexcept {
    return t_current_loop;
}

EventLoop::EventLoop(const EngineConfig& config, uint16_t pbuf_entries, size_t buffer_size)
    : buffer_pool_(DEFAULT_BGID, pbuf_entries, buffer_size),
      engine_(IoEngine::create(config, buffer_pool_)) {
}

EventLoop::EventLoop(uint32_t entries, uint16_t pbuf_entries, size_t buffer_size)
    : buffer_pool_(DEFAULT_BGID, pbuf_entries, buffer_size) {
    EngineConfig cfg;
    cfg.entries = entries;
    engine_ = IoEngine::create(cfg, buffer_pool_);
}

EventLoop::~EventLoop() {
    stop();
    drain_post_queue();
    if (engine_) {
        engine_->process_completions();
    }
    roots_.destroy_all();
}

void EventLoop::pin_to_core(int core_id) {
    if (core_id < 0 || core_id >= CPU_SETSIZE) {
        throw std::invalid_argument("Invalid core_id: " + std::to_string(core_id));
    }
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core_id, &cpuset);
    int rc = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
    if (rc != 0) {
        throw std::system_error(rc, std::generic_category(), "pthread_setaffinity_np failed");
    }
}

void EventLoop::spawn(Task<void> task) {
    spawn(std::move(task), nullptr, nullptr);
}

void EventLoop::spawn(Task<void> task, RootCompleteFn on_complete, void* complete_ctx) {
    auto h = task.release();
    if (!h) {
        if (on_complete) on_complete(complete_ctx, nullptr);
        return;
    }
    auto& p = h.promise();
    p.root_handle_ = h;
    p.root_on_complete_ = on_complete;
    p.root_complete_ctx_ = complete_ctx;
    roots_.link(&p);
    // If it runs to completion right here, its final awaiter unlinks and destroys it.
    h.resume();
}

void EventLoop::post(std::function<void()> fn) {
    if (!fn) return;
    {
        std::lock_guard<std::mutex> lock(post_mutex_);
        post_queue_.push_back(std::move(fn));
        has_posts_.store(true, std::memory_order_release);
    }
    if (engine_) {
        engine_->wakeup();
    }
}

void EventLoop::drain_post_queue() {
    if (!has_posts_.load(std::memory_order_acquire)) return;
    std::vector<std::function<void()>> local_queue;
    {
        std::lock_guard<std::mutex> lock(post_mutex_);
        has_posts_.store(false, std::memory_order_relaxed);
        if (post_queue_.empty()) return;
        local_queue.swap(post_queue_);
    }
    for (auto& fn : local_queue) {
        try {
            fn();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[EventLoop] Uncaught exception in posted task: %s\n", e.what());
        } catch (...) {
            std::fprintf(stderr, "[EventLoop] Uncaught unknown exception in posted task\n");
        }
    }
}

void EventLoop::stop() noexcept {
    running_.store(false, std::memory_order_release);
    if (engine_) {
        engine_->wakeup();
    }
}

void EventLoop::run() {
#ifdef PR_SET_TIMERSLACK
    ::prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
#endif
    struct LoopGuard {
        EventLoop* prev;
        uint64_t   prev_epoch;
        explicit LoopGuard(EventLoop* cur) noexcept
            : prev(t_current_loop), prev_epoch(tls_loop_epoch_) {
            t_current_loop = cur;
            if (!prev) {
                static thread_local uint64_t tls_next_epoch{1};
                tls_loop_epoch_ = tls_next_epoch++;
                if (tls_loop_epoch_ == 0) tls_loop_epoch_ = tls_next_epoch++;
            }
        }
        ~LoopGuard() {
            t_current_loop = prev;
            if (!prev) {
                tls_loop_epoch_ = prev_epoch;
            }
        }
    } guard(this);

    running_.store(true, std::memory_order_release);

    while (running_.load(std::memory_order_acquire)) {
        drain_post_queue();
        if (roots_.size == 0) {
            break;
        }

        engine_->submit_and_wait(1);
        if (++tls_loop_epoch_ == 0) ++tls_loop_epoch_;
        engine_->process_completions();
        drain_post_queue();
        buffer_pool_.flush_returns();

        if (roots_.size == 0) {
            break;
        }
    }

    drain_post_queue();
    if (engine_) {
        engine_->process_completions();
    }

    running_.store(false, std::memory_order_release);
}

} // namespace aegon::core
