#include "stm/detail/context.hpp"

#include <atomic>
#include <stdexcept>

namespace stm {

namespace {
std::atomic<Strategy> g_strategy{Strategy::TL2};
}  // namespace

void set_strategy(Strategy s) noexcept {
    g_strategy.store(s, std::memory_order_relaxed);
}

Strategy get_strategy() noexcept {
    return g_strategy.load(std::memory_order_relaxed);
}

namespace detail {

thread_local TransactionContext* active_transaction = nullptr;

TransactionContext& thread_context() {
    thread_local TransactionContext ctx;
    return ctx;
}

std::mutex& fallback_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::atomic<std::uint64_t>& global_version_clock() {
    static std::atomic<std::uint64_t> clock{0};
    return clock;
}

ActiveTransactionGuard::ActiveTransactionGuard(TransactionContext& tx) {
    if (active_transaction != nullptr) {
        throw std::logic_error("nested STM transactions are not supported");
    }
    active_transaction = &tx;
}

ActiveTransactionGuard::~ActiveTransactionGuard() {
    active_transaction = nullptr;
}

void TransactionContext::reset() noexcept {
    read_set_.clear();
    write_set_.clear();
    start_version_ = 0;
}

void TransactionContext::begin() {
    abort();
    strategy_ = get_strategy();
    if (strategy_ != Strategy::EagerPess) {
        start_version_ = global_version_clock().load();
    }
}

bool TransactionContext::commit() {
    // Strategy 4: Eager versioning, pessimistic reads & writes.
    // All locks are already held and writes are already in-place -> just release locks.
    if (strategy_ == Strategy::EagerPess) {
        for (auto& entry : write_set_) {
            if (entry.lock_acquired) {
                entry.lock_acquired = false;
                entry.target->rw_lock_.store(0, std::memory_order_release);
            }
        }
        for (auto& [address, _] : read_set_) {
            address->rw_lock_.fetch_sub(1, std::memory_order_release);
        }
        reset();
        return true;
    }

    auto release_locks = [&]() {
        for (auto& value : write_set_) {
            if (value.lock_acquired) {
                value.lock_acquired = false;
                value.target->version_lock_.fetch_and(~uint64_t{1});
            }
        }
    };

    // Strategy 1 (TL2) acquires write locks at commit time.
    // Strategies 2 (OSTM) and 3 (EagerOpt) already acquired them in write().
    if (strategy_ == Strategy::TL2) {
        for (auto& entry : write_set_) {
            if (!entry.publish) {
                release_locks();
                throw std::logic_error("Missing publish function");
            }
            uint64_t expected = entry.target->version_lock_.load();

            if (expected & 1ULL) {
                release_locks();
                return false;
            }

            if (!entry.target->version_lock_.compare_exchange_strong(expected, expected | 1ULL)) {
                release_locks();
                return false;
            }

            entry.lock_acquired = true;
        }
    }

    const uint64_t commit_version = write_set_.empty() ? 0 : global_version_clock().fetch_add(1) + 1;

    // Validate optimistic read set (shared by TL2, OSTM, and EagerOpt).
    for (auto& [address, old_version] : read_set_) {
        std::uint64_t state = address->version_lock_.load();
        std::uint64_t new_version = state >> 1;
        bool locked = state & 1ULL;
        bool locked_by_us = false;
        for (const auto& entry : write_set_) {
            if (entry.target == address) {
                locked_by_us = true;
                break;
            }
        }

        if (new_version != old_version || (locked && !locked_by_us)) {
            if (strategy_ == Strategy::EagerOpt) {
                abort();  // Must undo in-place writes before releasing locks
            } else {
                release_locks();
            }
            return false;
        }
    }

    // Lazy strategies (TL2, OSTM) publish buffered writes now.
    if (strategy_ == Strategy::TL2 || strategy_ == Strategy::OSTM) {
        for (auto& entry : write_set_) {
            entry.publish();
        }
    }

    for (auto& entry : write_set_) {
        entry.target->version_lock_.store(commit_version << 1);
        entry.lock_acquired = false;
    }

    reset();
    return true;
}

void TransactionContext::abort() noexcept {
    // Eager strategies must restore original values in reverse order while holding locks.
    if (strategy_ == Strategy::EagerOpt || strategy_ == Strategy::EagerPess) {
        for (auto it = write_set_.rbegin(); it != write_set_.rend(); ++it) {
            if (it->undo) {
                it->undo();
            }
        }
    }

    if (strategy_ == Strategy::EagerPess) {
        for (auto& entry : write_set_) {
            if (entry.lock_acquired) {
                entry.lock_acquired = false;
                entry.target->rw_lock_.store(0, std::memory_order_release);
            }
        }
        for (auto& [address, _] : read_set_) {
            address->rw_lock_.fetch_sub(1, std::memory_order_release);
        }
    } else {
        for (auto& value : write_set_) {
            if (value.lock_acquired) {
                value.lock_acquired = false;
                value.target->version_lock_.fetch_and(~uint64_t{1});
            }
        }
    }

    reset();
}

}  // namespace detail
}  // namespace stm