#include "core/engine/IoUringEngine.h"
#include "core/BufferPool.h"
#include <unistd.h>
#include <cstring>
#include <system_error>
#include <sys/eventfd.h>
#include <poll.h>
#include <algorithm>
#include <ctime>

namespace aegon::core {

namespace {
inline uint64_t monotonic_ns() noexcept {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(ts.tv_nsec);
}
} // namespace


void IoUringEngine::init(const EngineConfig& config) {
    struct io_uring_params params{};

    uint32_t base_flags = config.flags |
                          IORING_SETUP_SINGLE_ISSUER |
#ifdef IORING_SETUP_DEFER_TASKRUN
                          IORING_SETUP_DEFER_TASKRUN |
#else
                          IORING_SETUP_COOP_TASKRUN |
                          IORING_SETUP_TASKRUN_FLAG |
#endif
                          IORING_SETUP_SUBMIT_ALL;

    uint32_t entries = config.entries > 0 ? config.entries : 4096;
    int ret = -EINVAL;
    for (;;) {
#ifdef IORING_SETUP_NO_SQARRAY
        std::memset(&params, 0, sizeof(params));
        params.flags = base_flags | IORING_SETUP_NO_SQARRAY;
        ret = io_uring_queue_init_params(entries, &ring_, &params);
        if (ret == -EINVAL) {
            std::memset(&params, 0, sizeof(params));
            params.flags = base_flags;
            ret = io_uring_queue_init_params(entries, &ring_, &params);
        }
#else
        std::memset(&params, 0, sizeof(params));
        params.flags = base_flags;
        ret = io_uring_queue_init_params(entries, &ring_, &params);
#endif
        if (ret == 0) break;
        if ((ret == -ENOMEM || ret == -EPERM) && entries > 256) {
            entries /= 2;
        } else {
            break;
        }
    }
    if (ret != 0) {
        throw std::system_error(-ret, std::generic_category(), "io_uring_queue_init_params failed");
    }
    initialized_ = true;

    (void)io_uring_ring_dontfork(&ring_);
    (void)io_uring_register_ring_fd(&ring_);

    if (config.direct_fd_count > 0) {
        register_direct_fds(config.direct_fd_count);
    }
}

IoUringEngine::IoUringEngine(const EngineConfig& config, BufferPool* pool) {
    init(config);
    if (pool) {
        pool->register_with_io_uring(&ring_);
    }
    wakeup_fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wakeup_fd_ >= 0) {
        arm_wakeup();
    }
}

void IoUringEngine::WakeupAwaiter::submit() noexcept {
    if (engine.wakeup_fd_ < 0) return;
    struct io_uring_sqe* sqe = engine.acquire_sqe();
    if (!sqe) return;
    io_uring_prep_poll_add(sqe, engine.wakeup_fd_, POLLIN);
    io_uring_sqe_set_data(sqe, this);
}

void IoUringEngine::WakeupAwaiter::on_completion(int res, uint32_t /*flags*/) noexcept {
    if (res > 0 && engine.wakeup_fd_ >= 0) {
        uint64_t v = 0;
        (void)::read(engine.wakeup_fd_, &v, sizeof(v));
    }
    if (engine.wakeup_fd_ >= 0) {
        submit();
    }
}

void IoUringEngine::arm_wakeup() noexcept {
    wakeup_awaiter_.submit();
}

void IoUringEngine::register_buffer_pool(BufferPool& pool, bool register_buffers) {
    pool.register_with_io_uring(&ring_, register_buffers);
}

IoUringEngine::~IoUringEngine() {
    int wfd = wakeup_fd_;
    wakeup_fd_ = -1;
    if (wfd >= 0) {
        ::close(wfd);
    }
    if (initialized_) {
        if (files_registered_) {
            io_uring_unregister_files(&ring_);
            files_registered_ = false;
        }
        io_uring_queue_exit(&ring_);
        initialized_ = false;
    }
}

IoUringEngine::IoUringEngine(IoUringEngine&& other) noexcept
    : ring_(other.ring_),
      initialized_(other.initialized_),
      files_registered_(other.files_registered_),
      direct_fd_slots_(other.direct_fd_slots_),
      wakeup_fd_(other.wakeup_fd_) {
    other.initialized_      = false;
    other.files_registered_ = false;
    other.direct_fd_slots_  = 0;
    other.wakeup_fd_        = -1;
    std::memset(&other.ring_, 0, sizeof(other.ring_));
}

IoUringEngine& IoUringEngine::operator=(IoUringEngine&& other) noexcept {
    if (this != &other) {
        if (wakeup_fd_ >= 0) {
            ::close(wakeup_fd_);
        }
        if (initialized_) {
            if (files_registered_) {
                io_uring_unregister_files(&ring_);
            }
            io_uring_queue_exit(&ring_);
        }

        ring_             = other.ring_;
        initialized_      = other.initialized_;
        files_registered_ = other.files_registered_;
        direct_fd_slots_  = other.direct_fd_slots_;
        wakeup_fd_        = other.wakeup_fd_;

        other.initialized_      = false;
        other.files_registered_ = false;
        other.direct_fd_slots_  = 0;
        other.wakeup_fd_        = -1;
        std::memset(&other.ring_, 0, sizeof(other.ring_));
    }
    return *this;
}

void IoUringEngine::wakeup() noexcept {
    if (wakeup_fd_ >= 0) {
        uint64_t one = 1;
        (void)::write(wakeup_fd_, &one, sizeof(one));
    }
}

struct io_uring_sqe* IoUringEngine::acquire_sqe() noexcept {
    struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    if (!sqe) [[unlikely]] {
        (void)io_uring_submit(&ring_);
        sqe = io_uring_get_sqe(&ring_);
    }
    return sqe;
}

int IoUringEngine::submit_and_wait(uint32_t min_complete) {
    if (!initialized_) return -1;
    if (active_timers_ == 0 || min_complete == 0) {
        return io_uring_submit_and_wait(&ring_, min_complete);
    }
    const uint64_t now = now_ns_ ? now_ns_ : monotonic_ns();
    const uint64_t due = earliest_due_ns();
    if (due <= now || io_uring_cq_ready(&ring_) > 0) {
        return io_uring_submit_and_get_events(&ring_);
    }
    const uint64_t wait = due - now;
    __kernel_timespec ts{};
    ts.tv_sec = static_cast<long long>(wait / 1'000'000'000ULL);
    ts.tv_nsec = static_cast<long long>(wait % 1'000'000'000ULL);
    struct io_uring_cqe* cqe = nullptr;
    int ret = io_uring_submit_and_wait_timeout(&ring_, &cqe, min_complete, &ts, nullptr);
    return ret == -ETIME ? 0 : ret;
}

size_t IoUringEngine::process_completions() noexcept {
    if (!initialized_) return 0;
    now_ns_ = 0;

    struct io_uring_cqe* cqe = nullptr;
    unsigned head = 0;
    size_t count = 0;

    io_uring_for_each_cqe(&ring_, head, cqe) {
        ++count;
        uint64_t user_data = cqe->user_data;
        int res            = cqe->res;
        uint32_t flags     = cqe->flags;

        // LIBURING_UDATA_TIMEOUT: the internal timeout liburing submits for a bounded wait
        // on kernels without IORING_FEAT_EXT_ARG. Not an awaiter.
        if (user_data != 0 && user_data != LIBURING_UDATA_TIMEOUT) {
            if (!cancelled_user_data_.empty()) {
                auto it = cancelled_user_data_.find(user_data);
                if (it != cancelled_user_data_.end()) {
                    if ((flags & 0x02 /* IORING_CQE_F_MORE */) == 0 || res < 0) {
                        cancelled_user_data_.erase(it);
                    }
                    continue;
                }
            }
            auto* awaiter = reinterpret_cast<IoAwaiter*>(user_data);
            awaiter->on_completion(res, flags);
        }
    }

    if (count > 0) {
        io_uring_cq_advance(&ring_, static_cast<unsigned>(count));
    }

    if (has_posted_.load(std::memory_order_acquire)) {
        // Taken out under the lock and run outside it: a completion that resumes a
        // coroutine which posts again must not re-enter posted_mutex_.
        std::deque<PostedCompletion> ready;
        {
            std::lock_guard<std::mutex> lock(posted_mutex_);
            has_posted_.store(false, std::memory_order_relaxed);
            ready.swap(posted_completions_);
        }
        for (const auto& comp : ready) {
            if (comp.awaiter) {
                comp.awaiter->on_completion(comp.res, 0);
                ++count;
            }
        }
    }
    count += fire_timers();
    return count;
}

// ---------------------------------------------------------------------------
// Awaiter Submissions
// ---------------------------------------------------------------------------

void IoUringEngine::submit_accept(AcceptAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_accept(sqe, aw.listen_fd, reinterpret_cast<sockaddr*>(&aw.addr), &aw.addr_len, SOCK_CLOEXEC);
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_multishot_accept(MultishotAcceptStream::StreamState& st) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        st.result = -EBUSY;
        resume_continuation(st);
        return;
    }
    if (st.use_direct) {
        io_uring_prep_multishot_accept_direct(sqe, st.listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    } else {
        io_uring_prep_multishot_accept(sqe, st.listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    }
    io_uring_sqe_set_data(sqe, &st);
    st.armed = true;
}

void IoUringEngine::cancel_multishot_accept(MultishotAcceptStream::StreamState& st) noexcept {
    if (st.armed && initialized_) {
        cancelled_user_data_.insert(reinterpret_cast<uint64_t>(&st));
        struct io_uring_sqe* sqe = acquire_sqe();
        if (sqe) {
            io_uring_prep_cancel64(sqe, reinterpret_cast<uint64_t>(&st), 0);
            io_uring_sqe_set_data(sqe, nullptr);
            (void)io_uring_submit(&ring_);
        }
        st.armed = false;
    }
}

void IoUringEngine::submit_recv_provided(RecvProvidedAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_recv(sqe, aw.socket_fd, nullptr, 0, 0);
    sqe->flags    |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = aw.bgid;
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_multishot_recv(MultishotRecvStream::StreamState& st) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        st.result = -EBUSY;
        resume_continuation(st);
        return;
    }
    io_uring_prep_recv_multishot(sqe, st.socket_fd, nullptr, 0, 0);
    sqe->flags    |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = st.bgid;
    io_uring_sqe_set_data(sqe, &st);
    st.armed = true;
}

void IoUringEngine::cancel_multishot_recv(MultishotRecvStream::StreamState& st) noexcept {
    if (st.armed && initialized_) {
        cancelled_user_data_.insert(reinterpret_cast<uint64_t>(&st));
        struct io_uring_sqe* sqe = acquire_sqe();
        if (sqe) {
            io_uring_prep_cancel64(sqe, reinterpret_cast<uint64_t>(&st), 0);
            io_uring_sqe_set_data(sqe, nullptr);
            (void)io_uring_submit(&ring_);
        }
        st.armed = false;
    }
}

void IoUringEngine::submit_raw_multishot_recv(IoAwaiter& aw, os_socket_t fd, uint16_t bgid) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.on_completion(-EBUSY, 0);
        return;
    }
    io_uring_prep_recv_multishot(sqe, fd, nullptr, 0, 0);
    sqe->flags    |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = bgid;
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::cancel_raw_multishot_recv(IoAwaiter& aw) noexcept {
    if (!initialized_) return;
    struct io_uring_sqe* sqe = acquire_sqe();
    if (sqe) {
        io_uring_prep_cancel64(sqe, reinterpret_cast<uint64_t>(&aw), 0);
        io_uring_sqe_set_data(sqe, nullptr);
    }
}

void IoUringEngine::submit_close_fd(os_socket_t fd) noexcept {
    if (fd == INVALID_OS_SOCKET || fd < 0) return;
    if (initialized_) {
        struct io_uring_sqe* sqe = acquire_sqe();
        if (sqe) {
            io_uring_prep_close(sqe, fd);
            io_uring_sqe_set_data(sqe, nullptr);
            return;
        }
    }
    close_socket(fd);
}

void IoUringEngine::submit_recv(RecvAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_recv(sqe, aw.socket_fd, aw.buf, aw.len, aw.flags_arg);
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_send(SendAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_send(sqe, aw.socket_fd, aw.buf, aw.len, MSG_NOSIGNAL);
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_send_zc(SendZcAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    if (aw.fixed_buf_idx >= 0) {
        io_uring_prep_send_zc_fixed(sqe, aw.socket_fd, aw.buf, aw.len, MSG_NOSIGNAL,
                                    static_cast<unsigned>(aw.zc_flags),
                                    static_cast<unsigned>(aw.fixed_buf_idx));
    } else {
        io_uring_prep_send_zc(sqe, aw.socket_fd, aw.buf, aw.len, MSG_NOSIGNAL,
                              static_cast<unsigned>(aw.zc_flags));
    }
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_splice(SpliceAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_splice(sqe, aw.fd_in, aw.off_in, aw.fd_out, aw.off_out, aw.nbytes, aw.splice_flags);
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_connect(ConnectAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_connect(sqe, aw.socket_fd, reinterpret_cast<const sockaddr*>(&aw.addr), aw.addr_len);
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_poll(PollAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_poll_add(sqe, aw.fd, aw.poll_mask);
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::wheel_insert(TimeoutAwaiter& aw, uint64_t due_tick) noexcept {
    if (due_tick < wheel_cursor_tick_) {
        due_tick = wheel_cursor_tick_;
    }
    const uint64_t delta = due_tick - wheel_cursor_tick_;
    if (delta < TIMER_WHEEL_SIZE) {
        const size_t slot = static_cast<size_t>(due_tick & TIMER_WHEEL_MASK);
        TimeoutAwaiter* old_head = wheel_[slot];
        aw.timer_prev = nullptr;
        aw.timer_next = old_head;
        if (old_head) {
            old_head->timer_prev = &aw;
        } else {
            wheel_bitmap_[slot >> 6] |= (1ULL << (slot & 63));
        }
        wheel_[slot] = &aw;
        aw.heap_index = slot;
    } else {
        aw.timer_prev = nullptr;
        aw.timer_next = nullptr;
        aw.heap_index = TIMER_OVERFLOW_SLOT;
        overflow_timers_.push_back(&aw);
    }
    ++active_timers_;
}

void IoUringEngine::wheel_unlink(TimeoutAwaiter& aw) noexcept {
    const size_t slot = aw.heap_index;
    if (slot == TimeoutAwaiter::npos) return;
    if (slot == TIMER_OVERFLOW_SLOT) {
        for (size_t i = 0; i < overflow_timers_.size(); ++i) {
            if (overflow_timers_[i] == &aw) {
                overflow_timers_[i] = overflow_timers_.back();
                overflow_timers_.pop_back();
                break;
            }
        }
    } else {
        if (aw.timer_prev) {
            aw.timer_prev->timer_next = aw.timer_next;
        } else {
            wheel_[slot] = aw.timer_next;
        }
        if (aw.timer_next) {
            aw.timer_next->timer_prev = aw.timer_prev;
        }
        if (!wheel_[slot]) {
            wheel_bitmap_[slot >> 6] &= ~(1ULL << (slot & 63));
        }
    }
    aw.timer_prev = nullptr;
    aw.timer_next = nullptr;
    aw.heap_index = TimeoutAwaiter::npos;
    --active_timers_;
}

uint64_t IoUringEngine::earliest_due_ns() const noexcept {
    uint64_t best = UINT64_MAX;
    const size_t num_words = TIMER_WHEEL_SIZE / 64;
    const size_t start_slot = static_cast<size_t>(wheel_cursor_tick_ & TIMER_WHEEL_MASK);
    const size_t start_word = start_slot >> 6;
    const unsigned start_bit = static_cast<unsigned>(start_slot & 63);

    uint64_t w0 = wheel_bitmap_[start_word] & (~0ULL << start_bit);
    if (w0 != 0) {
        unsigned b = static_cast<unsigned>(std::countr_zero(w0));
        uint64_t delta = b - start_bit;
        best = (wheel_cursor_tick_ + delta) << TIMER_TICK_SHIFT;
    } else {
        for (size_t step = 1; step < num_words; ++step) {
            size_t wi = (start_word + step) & (num_words - 1);
            if (wheel_bitmap_[wi] != 0) {
                unsigned b = static_cast<unsigned>(std::countr_zero(wheel_bitmap_[wi]));
                uint64_t delta = step * 64ULL - start_bit + b;
                best = (wheel_cursor_tick_ + delta) << TIMER_TICK_SHIFT;
                break;
            }
        }
        if (best == UINT64_MAX && start_bit > 0) {
            uint64_t wrap_w = wheel_bitmap_[start_word] & ((1ULL << start_bit) - 1ULL);
            if (wrap_w != 0) {
                unsigned b = static_cast<unsigned>(std::countr_zero(wrap_w));
                uint64_t delta = TIMER_WHEEL_SIZE - start_bit + b;
                best = (wheel_cursor_tick_ + delta) << TIMER_TICK_SHIFT;
            }
        }
    }

    for (const TimeoutAwaiter* aw : overflow_timers_) {
        if (aw->deadline_ns < best) best = aw->deadline_ns;
    }
    return best;
}

void IoUringEngine::submit_timeout(TimeoutAwaiter& aw) noexcept {
    if (now_ns_ == 0) {
        now_ns_ = monotonic_ns();
    }
    const uint64_t now = now_ns_;
    aw.deadline_ns = now + aw.ns;
    const uint64_t now_tick = now >> TIMER_TICK_SHIFT;
    if (active_timers_ == 0) {
        wheel_cursor_tick_ = now_tick;
    }
    const uint64_t due_tick = (aw.ns == 0)
        ? now_tick
        : ((aw.deadline_ns + ((1ULL << TIMER_TICK_SHIFT) - 1ULL)) >> TIMER_TICK_SHIFT);
    wheel_insert(aw, due_tick);
}

void IoUringEngine::cancel_timeout(TimeoutAwaiter& aw) noexcept {
    wheel_unlink(aw);
}

size_t IoUringEngine::fire_timers() noexcept {
    if (active_timers_ == 0) {
        now_ns_ = 0;
        return 0;
    }
    const uint64_t now = monotonic_ns();
    now_ns_ = now;
    const uint64_t now_tick = now >> TIMER_TICK_SHIFT;
    size_t fired = 0;

    if (now_tick >= wheel_cursor_tick_) {
        const uint64_t span = std::min<uint64_t>(now_tick - wheel_cursor_tick_ + 1ULL, TIMER_WHEEL_SIZE);
        for (uint64_t i = 0; i < span; ++i) {
            const size_t slot = static_cast<size_t>((wheel_cursor_tick_ + i) & TIMER_WHEEL_MASK);
            while (TimeoutAwaiter* aw = wheel_[slot]) {
                wheel_unlink(*aw);
                ++fired;
                aw->on_completion(-ETIME, 0);
            }
        }
        wheel_cursor_tick_ = now_tick + 1ULL;
    }

    if (!overflow_timers_.empty()) {
        size_t i = 0;
        while (i < overflow_timers_.size()) {
            TimeoutAwaiter* aw = overflow_timers_[i];
            if (aw->deadline_ns <= now) {
                overflow_timers_[i] = overflow_timers_.back();
                overflow_timers_.pop_back();
                aw->heap_index = TimeoutAwaiter::npos;
                --active_timers_;
                ++fired;
                aw->on_completion(-ETIME, 0);
            } else {
                const uint64_t due_tick = (aw->deadline_ns + ((1ULL << TIMER_TICK_SHIFT) - 1ULL)) >> TIMER_TICK_SHIFT;
                if (due_tick >= wheel_cursor_tick_ && (due_tick - wheel_cursor_tick_) < TIMER_WHEEL_SIZE) {
                    overflow_timers_[i] = overflow_timers_.back();
                    overflow_timers_.pop_back();
                    aw->heap_index = TimeoutAwaiter::npos;
                    --active_timers_;
                    wheel_insert(*aw, due_tick);
                } else {
                    ++i;
                }
            }
        }
    }
    return fired;
}

void IoUringEngine::submit_close(CloseAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_close(sqe, aw.fd);
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_shutdown(ShutdownAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_shutdown(sqe, aw.fd, aw.how);
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_cancel(CancelAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    cancelled_user_data_.insert(aw.user_data);
    io_uring_prep_cancel64(sqe, aw.user_data, aw.cancel_flags);
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_recvmsg(RecvmsgAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_recvmsg(sqe, aw.socket_fd, aw.msg, 0);
    io_uring_sqe_set_data(sqe, &aw);
}

// ---------------------------------------------------------------------------
// Direct file descriptor registration
// ---------------------------------------------------------------------------

bool IoUringEngine::register_direct_fds(unsigned count) noexcept {
    if (!initialized_ || files_registered_ || count == 0) return false;
    std::vector<int> files(count, -1);
    int ret = io_uring_register_files(&ring_, files.data(), count);
    if (ret != 0) {
        return false;
    }
    files_registered_ = true;
    direct_fd_slots_  = count;
    return true;
}

void IoUringEngine::update_direct_fd(unsigned slot, int fd) {
    if (!files_registered_ || slot >= direct_fd_slots_) {
        throw std::out_of_range("Direct fd slot out of range or files not registered");
    }
    int ret = io_uring_register_files_update(&ring_, slot, &fd, 1);
    if (ret < 0) {
        throw std::system_error(-ret, std::generic_category(), "io_uring_register_files_update failed");
    }
}

void IoUringEngine::remove_direct_fd(unsigned slot) noexcept {
    if (!files_registered_ || slot >= direct_fd_slots_) return;
    int minus_one = -1;
    (void)io_uring_register_files_update(&ring_, slot, &minus_one, 1);
}

void IoUringEngine::post_completion(IoAwaiter* aw, int res) noexcept {
    {
        std::lock_guard<std::mutex> lock(posted_mutex_);
        posted_completions_.push_back({aw, res});
        has_posted_.store(true, std::memory_order_release);
    }
    wakeup();
}

void IoUringEngine::submit_read(ReadAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    if (aw.fixed_buf_idx >= 0) {
        io_uring_prep_read_fixed(sqe, aw.fd, aw.buf, static_cast<unsigned>(aw.len),
                                 aw.offset >= 0 ? static_cast<__u64>(aw.offset) : -1ULL,
                                 aw.fixed_buf_idx);
    } else {
        io_uring_prep_read(sqe, aw.fd, aw.buf, static_cast<unsigned>(aw.len),
                           aw.offset >= 0 ? static_cast<__u64>(aw.offset) : -1ULL);
    }
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_write(WriteAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    if (aw.fixed_buf_idx >= 0) {
        io_uring_prep_write_fixed(sqe, aw.fd, aw.buf, static_cast<unsigned>(aw.len),
                                  aw.offset >= 0 ? static_cast<__u64>(aw.offset) : -1ULL,
                                  aw.fixed_buf_idx);
    } else {
        io_uring_prep_write(sqe, aw.fd, aw.buf, static_cast<unsigned>(aw.len),
                            aw.offset >= 0 ? static_cast<__u64>(aw.offset) : -1ULL);
    }
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_fsync(FsyncAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_fsync(sqe, aw.fd, aw.fsync_flags);
    io_uring_sqe_set_data(sqe, &aw);
}

void IoUringEngine::submit_fallocate(FallocateAwaiter& aw) noexcept {
    struct io_uring_sqe* sqe = acquire_sqe();
    if (!sqe) [[unlikely]] {
        aw.result = -EBUSY;
        resume_continuation(aw);
        return;
    }
    io_uring_prep_fallocate(sqe, aw.fd, aw.mode,
                            static_cast<__u64>(aw.offset),
                            static_cast<__u64>(aw.len));
    io_uring_sqe_set_data(sqe, &aw);
}

} // namespace aegon::core
