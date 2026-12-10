#include "stm/detail/context.hpp"

#include <atomic>
#include <stdexcept>

namespace stm::detail {

std::mutex& fallback_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::atomic<std::uint64_t>& global_version_clock() {
    static std::atomic<std::uint64_t> clock{0};
    return clock;
}

template <Strategy S>
void TransactionContext<S>::reset() noexcept {
    read_set_.clear();
    write_set_.clear();
    start_version_ = 0;
}

template <Strategy S>
void TransactionContext<S>::begin() {
    abort();
    if constexpr (S != Strategy::EagerPess) {
        start_version_ = global_version_clock().load(std::memory_order_acquire);
    }
}

template <Strategy S>
bool TransactionContext<S>::commit() {
    if constexpr (S == Strategy::EagerPess) {
        for (auto& entry : write_set_) {
            if (entry.lock_acquired) {
                entry.lock_acquired = false;
                entry.target->rw_lock_.store(0, std::memory_order_release);
            }
        }
        for (const auto* address : read_set_) {
            address->rw_lock_.fetch_sub(1, std::memory_order_release);
        }
        reset();
        return true;
    } else {
        auto release_locks = [&]() {
            for (auto& value : write_set_) {
                if (value.lock_acquired) {
                    value.lock_acquired = false;
                    value.target->version_lock_.fetch_and(~uint64_t{1}, std::memory_order_release);
                }
            }
        };

        if constexpr (S == Strategy::TL2) {
            for (auto& entry : write_set_) {
                if (!entry.publish) {
                    release_locks();
                    throw std::logic_error("Missing publish function");
                }
                uint64_t expected = entry.target->version_lock_.load(std::memory_order_relaxed);

                if (expected & 1ULL) {
                    release_locks();
                    return false;
                }

                if (!entry.target->version_lock_.compare_exchange_strong(
                        expected, expected | 1ULL,
                        std::memory_order_acquire, std::memory_order_relaxed)) {
                    release_locks();
                    return false;
                }

                entry.lock_acquired = true;
            }
        }

        const uint64_t commit_version =
            write_set_.empty() ? 0 : global_version_clock().fetch_add(1, std::memory_order_acq_rel) + 1;

        for (auto& [address, old_version] : read_set_) {
            std::uint64_t state = address->version_lock_.load(std::memory_order_acquire);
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
                if constexpr (S == Strategy::EagerOpt) {
                    abort();
                } else {
                    release_locks();
                }
                return false;
            }
        }

        if constexpr (S == Strategy::TL2 || S == Strategy::OSTM) {
            for (auto& entry : write_set_) {
                entry.publish();
            }
        }

        for (auto& entry : write_set_) {
            entry.target->version_lock_.store(commit_version << 1, std::memory_order_release);
            entry.lock_acquired = false;
        }

        reset();
        return true;
    }
}

template <Strategy S>
void TransactionContext<S>::abort() noexcept {
    if constexpr (S == Strategy::EagerOpt || S == Strategy::EagerPess) {
        for (auto it = write_set_.rbegin(); it != write_set_.rend(); ++it) {
            if (it->undo) {
                it->undo();
            }
        }
    }

    if constexpr (S == Strategy::EagerPess) {
        for (auto& entry : write_set_) {
            if (entry.lock_acquired) {
                entry.lock_acquired = false;
                entry.target->rw_lock_.store(0, std::memory_order_release);
            }
        }
        for (const auto* address : read_set_) {
            address->rw_lock_.fetch_sub(1, std::memory_order_release);
        }
    } else if constexpr (S == Strategy::EagerOpt) {
        // Advance version on abort so concurrent optimistic readers cannot pass
        // before == after validation after observing a rolled-back speculative write.
        bool any_locked = false;
        for (const auto& value : write_set_) {
            if (value.lock_acquired) {
                any_locked = true;
                break;
            }
        }
        if (any_locked) {
            const std::uint64_t abort_version =
                global_version_clock().fetch_add(1, std::memory_order_acq_rel) + 1;
            for (auto& value : write_set_) {
                if (value.lock_acquired) {
                    value.lock_acquired = false;
                    value.target->version_lock_.store(abort_version << 1, std::memory_order_release);
                }
            }
        }
    } else {
        for (auto& value : write_set_) {
            if (value.lock_acquired) {
                value.lock_acquired = false;
                value.target->version_lock_.fetch_and(~uint64_t{1}, std::memory_order_release);
            }
        }
    }

    reset();
}

template class TransactionContext<Strategy::TL2>;
template class TransactionContext<Strategy::OSTM>;
template class TransactionContext<Strategy::EagerOpt>;
template class TransactionContext<Strategy::EagerPess>;

}  // namespace stm::detail