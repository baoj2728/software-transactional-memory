// stm::atomic<T, S>: a transactional variable, plus the per-strategy read()
// and write() logic that every load and store goes through.
#pragma once

#include "stm/detail/context.hpp"

#include <atomic>
#include <stdexcept>
#include <type_traits>

namespace stm {

// A shared variable that may only be accessed inside stm::atomic_run<S>.
// All accesses are routed to the calling thread's active transaction, which
// records them for conflict detection. T must be trivially copyable because
// values are copied around freely (into write buffers and undo logs).
// Not copyable, since the transaction tracks variables by address.
template <typename T, Strategy S>
class atomic final : public detail::VariableBase<S> {
    static_assert(std::is_trivially_copyable_v<T>,
                  "stm::atomic<T> requires a trivially copyable T");

public:
    explicit atomic(T initial) : value_(initial) {}

    atomic(const atomic&) = delete;
    atomic& operator=(const atomic&) = delete;

    // Transactional read. Throws std::logic_error outside atomic_run.
    T load() const {
        if (detail::active_transaction<S> == nullptr) {
            throw std::logic_error("stm::atomic::load requires atomic_run");
        }
        return detail::active_transaction<S>->read(*this);
    }

    // Transactional write. Throws std::logic_error outside atomic_run.
    void store(T value) {
        if (detail::active_transaction<S> == nullptr) {
            throw std::logic_error("stm::atomic::store requires atomic_run");
        }
        detail::active_transaction<S>->write(*this, value);
    }

    // Convenience operators; each is a transactional load and/or store.
    operator T() const {
        return load();
    }

    atomic& operator=(T value) {
        store(value);
        return *this;
    }

    atomic& operator+=(T value) {
        store(load() + value);
        return *this;
    }

    atomic& operator-=(T value) {
        store(load() - value);
        return *this;
    }

private:
    friend class detail::TransactionContext<S>;
    // The committed value (or, for eager strategies, possibly a speculative
    // one written by the transaction holding this variable's lock).
    // std::atomic so that optimistic readers can read it while a writer may be
    // storing to it without a data race.
    std::atomic<T> value_;
};

template <Strategy S>
template <typename T>
T detail::TransactionContext<S>::read(const stm::atomic<T, S>& variable) {
    if constexpr (S == Strategy::EagerPess) {
        // Pessimistic read: hold a shared (reader) lock until commit/abort.

        // Already written or read-locked by us: the value in memory is ours
        // (or protected by our lock), so read it directly.
        for (const auto& entry : write_set_) {
            if (entry.target == &variable) {
                return variable.value_.load(std::memory_order_relaxed);
            }
        }
        for (const auto* addr : read_set_) {
            if (addr == &variable) {
                return variable.value_.load(std::memory_order_relaxed);
            }
        }
        // Increment the reader count unless a writer holds the lock (-1), in
        // which case abort instead of waiting (no-wait avoids deadlock).
        std::int32_t cur = variable.rw_lock_.load(std::memory_order_acquire);
        while (true) {
            if (cur < 0) {
                throw detail::TransactionConflict{};
            }
            if (variable.rw_lock_.compare_exchange_weak(
                    cur, cur + 1, std::memory_order_acquire, std::memory_order_relaxed)) {
                read_set_.push_back(&variable);
                break;
            }
        }
        return variable.value_.load(std::memory_order_relaxed);
    } else {
        // Optimistic read (TL2, OSTM, EagerOpt): read without locking, then
        // check the version to make sure the value is consistent.

        // Read-your-own-writes. Lazy strategies return the buffered value;
        // EagerOpt already stored it in place (and holds the lock).
        for (const auto& entry : write_set_) {
            if (entry.target == &variable) {
                if constexpr (S == Strategy::EagerOpt) {
                    return variable.value_.load(std::memory_order_relaxed);
                } else {
                    return std::any_cast<T>(entry.buffered_value);
                }
            }
        }

        // Seqlock-style read: sample the lock word, read the value, sample the
        // lock word again. If the word was unlocked and unchanged, nobody wrote
        // the value in between.
        uint64_t before = variable.version_lock_.load(std::memory_order_acquire);

        // Locked: a writer is publishing (or, for EagerOpt, has a speculative
        // value in place). Abort rather than read a value that may change.
        if (before & 1ULL) {
            throw detail::TransactionConflict{};
        }

        // Committed after we started: reading it could mix old and new
        // snapshots, so abort (this is what keeps every attempt consistent,
        // even before commit-time validation).
        if ((before >> 1) > start_version_) {
            throw detail::TransactionConflict{};
        }

        const T value = variable.value_.load(std::memory_order_acquire);
        uint64_t after = variable.version_lock_.load(std::memory_order_acquire);

        if (before != after) {
            throw detail::TransactionConflict{};
        }

        // Record (variable, version) for commit-time validation. If we already
        // read this variable, its version must not have changed since.
        const uint64_t version = before >> 1;
        bool found = false;
        for (const auto& [addr, ver] : read_set_) {
            if (addr == &variable) {
                if (ver != version) {
                    throw detail::TransactionConflict{};
                }
                found = true;
                break;
            }
        }
        if (!found) {
            read_set_.emplace_back(&variable, version);
        }

        return value;
    }
}

template <Strategy S>
template <typename T>
void detail::TransactionContext<S>::write(stm::atomic<T, S>& variable, T value) {
    if constexpr (S == Strategy::EagerPess) {
        // Pessimistic, eager write: take the exclusive lock, log the old value,
        // write in place.

        // Already hold the write lock (and an undo entry): just overwrite.
        for (auto& entry : write_set_) {
            if (entry.target == &variable) {
                variable.value_.store(value, std::memory_order_relaxed);
                return;
            }
        }

        // If we hold a read lock on it, upgrade to a write lock. That only
        // works if we are the sole reader (count == 1); if anyone else is
        // reading, abort, since two readers both waiting to upgrade would
        // deadlock.
        bool upgraded = false;
        for (size_t i = 0; i < read_set_.size(); ++i) {
            if (read_set_[i] == &variable) {
                std::int32_t expected = 1;
                if (!variable.rw_lock_.compare_exchange_strong(
                        expected, -1, std::memory_order_acquire, std::memory_order_relaxed)) {
                    throw detail::TransactionConflict{};
                }
                // Our read lock became the write lock; stop tracking it as a read.
                read_set_[i] = read_set_.back();
                read_set_.pop_back();
                upgraded = true;
                break;
            }
        }

        // Otherwise acquire the write lock: only possible if nobody holds it.
        if (!upgraded) {
            std::int32_t expected = 0;
            if (!variable.rw_lock_.compare_exchange_strong(
                    expected, -1, std::memory_order_acquire, std::memory_order_relaxed)) {
                throw detail::TransactionConflict{};
            }
        }

        const T old_value = variable.value_.load(std::memory_order_relaxed);
        write_set_.push_back(detail::PendingWrite<S>{
            &variable,
            [&variable, old_value]() noexcept {
                variable.value_.store(old_value, std::memory_order_relaxed);
            },
            true
        });
        variable.value_.store(value, std::memory_order_relaxed);
    } else {
        // Second or later write to the same variable in this transaction.
        for (auto& entry : write_set_) {
            if (entry.target == &variable) {
                if constexpr (S == Strategy::EagerOpt) {
                    // The undo entry from the first write keeps the original
                    // value; just overwrite in place.
                    variable.value_.store(value, std::memory_order_release);
                } else {
                    // Replace the buffered value and what commit will publish.
                    entry.buffered_value = value;
                    entry.publish = [&variable, value]() noexcept {
                        variable.value_.store(value, std::memory_order_relaxed);
                    };
                }
                return;
            }
        }

        if constexpr (S == Strategy::TL2) {
            // TL2: buffer only. No lock until commit, so other transactions can
            // keep reading and writing this variable meanwhile.
            write_set_.push_back(detail::PendingWrite<S>{
                &variable,
                std::any(value),
                [&variable, value]() noexcept {
                    variable.value_.store(value, std::memory_order_relaxed);
                },
                false
            });
        } else {
            // OSTM / EagerOpt: encounter-time locking. Set the lock bit now and
            // hold it until commit/abort; if another writer has it, abort
            // immediately rather than wait.
            uint64_t expected = variable.version_lock_.load(std::memory_order_relaxed);
            if (expected & 1ULL) {
                throw detail::TransactionConflict{};
            }
            if (!variable.version_lock_.compare_exchange_strong(
                    expected, expected | 1ULL,
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                throw detail::TransactionConflict{};
            }

            if constexpr (S == Strategy::OSTM) {
                // Locked, but still lazy: buffer the value until commit.
                write_set_.push_back(detail::PendingWrite<S>{
                    &variable,
                    std::any(value),
                    [&variable, value]() noexcept {
                        variable.value_.store(value, std::memory_order_relaxed);
                    },
                    true
                });
            } else {  // Strategy::EagerOpt
                // Log the old value for abort(), then write in place.
                const T old_value = variable.value_.load(std::memory_order_relaxed);
                write_set_.push_back(detail::PendingWrite<S>{
                    &variable,
                    [&variable, old_value]() noexcept {
                        variable.value_.store(old_value, std::memory_order_relaxed);
                    },
                    true
                });
                // Release store orders the lock-bit CAS before this speculative write on ARM64.
                variable.value_.store(value, std::memory_order_release);
            }
        }
    }
}

}  // namespace stm
