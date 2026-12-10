// Transaction lifecycle (begin / commit / abort) for all four strategies.
//
// Every function is a template over the strategy; `if constexpr` picks the
// protocol-specific branch at compile time. The explicit instantiations at the
// bottom of the file compile one copy per strategy into the library.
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

// Clear the read/write sets. vector::clear() keeps the allocated capacity, so
// later transactions on this thread don't allocate again.
template <Strategy S>
void TransactionContext<S>::reset() noexcept {
    read_set_.clear();
    write_set_.clear();
    start_version_ = 0;
}

template <Strategy S>
void TransactionContext<S>::begin() {
    // Normally a no-op (the previous attempt already committed or aborted);
    // this makes sure no locks or undo entries leak into the new attempt.
    abort();
    if constexpr (S != Strategy::EagerPess) {
        // Snapshot time: every read must see a version no newer than this.
        start_version_ = global_version_clock().load(std::memory_order_acquire);
    }
}

template <Strategy S>
bool TransactionContext<S>::commit() {
    if constexpr (S == Strategy::EagerPess) {
        // Two-phase locking: every variable read or written is still locked,
        // so nobody else can have changed it and commit cannot fail. The new
        // values are already in memory; just release the locks.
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
        // Undo our lock acquisitions without changing any version. Used when
        // the commit fails before anything was published, so readers that saw
        // the old version are still correct.
        auto release_locks = [&]() {
            for (auto& value : write_set_) {
                if (value.lock_acquired) {
                    value.lock_acquired = false;
                    value.target->version_lock_.fetch_and(~uint64_t{1}, std::memory_order_release);
                }
            }
        };

        // Step 1 (TL2 only): lock the write set. OSTM and EagerOpt already
        // locked each variable when they first wrote it. If any lock is held
        // by someone else we give up immediately instead of waiting, so
        // commits can never deadlock.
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

        // Step 2: take a commit timestamp from the global clock. Read-only
        // transactions publish nothing, so they skip the shared increment.
        const uint64_t commit_version =
            write_set_.empty() ? 0 : global_version_clock().fetch_add(1, std::memory_order_acq_rel) + 1;

        // Step 3: validate the read set. Each variable we read must still have
        // the version we saw, and must not be locked by another transaction
        // (one we locked ourselves is fine). Otherwise some other transaction
        // committed or is committing to it, and our reads may be stale.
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
                    // Our speculative values are already in memory, so a
                    // plain unlock is not enough: abort() restores the old
                    // values and bumps their versions.
                    abort();
                } else {
                    release_locks();
                }
                return false;
            }
        }

        // Step 4 (lazy strategies): copy buffered values into the variables.
        // Safe to use relaxed stores here because we hold every write lock and
        // the release store in step 5 publishes them.
        if constexpr (S == Strategy::TL2 || S == Strategy::OSTM) {
            for (auto& entry : write_set_) {
                entry.publish();
            }
        }

        // Step 5: unlock each written variable and stamp it with the commit
        // version in a single release store (lock bit cleared).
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
    // Eager strategies wrote in place: restore the original values, newest
    // write first.
    if constexpr (S == Strategy::EagerOpt || S == Strategy::EagerPess) {
        for (auto it = write_set_.rbegin(); it != write_set_.rend(); ++it) {
            if (it->undo) {
                it->undo();
            }
        }
    }

    if constexpr (S == Strategy::EagerPess) {
        // Release write locks, then drop our reader counts.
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
        // (This is the ABA fix: without it, the variable would return to the
        // same version it had before our write, so a reader that saw our
        // speculative value would still validate.)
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
        // TL2 / OSTM: nothing was published, so just clear the lock bits and
        // keep the old versions.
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
