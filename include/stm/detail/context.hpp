// Internal data structures shared by all four STM protocols: the per-variable
// metadata (VariableBase), the write-set entry (PendingWrite), and the
// per-thread transaction state (TransactionContext). Users should include
// "stm/stm.hpp" instead of this header.
#pragma once

#include <any>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace stm {

// The four protocols from lecture. Each axis:
//   versioning: lazy = writes are buffered and published at commit;
//               eager = writes go to memory immediately, with an undo log.
//   reads/writes: optimistic = check for conflicts by validating versions;
//                 pessimistic = take a lock when the object is first accessed.
enum class Strategy {
    TL2,        // 1. Lazy versioning, optimistic reads, optimistic writes
    OSTM,       // 2. Lazy versioning, optimistic reads, pessimistic writes
    EagerOpt,   // 3. Eager versioning, optimistic reads, pessimistic writes
    EagerPess,  // 4. Eager versioning, pessimistic reads, pessimistic writes
};

template <typename T, Strategy S = Strategy::TL2>
class atomic;

namespace detail {

template <Strategy S>
class TransactionContext;

// Per-variable concurrency metadata; stm::atomic<T, S> inherits from it.
// It is specialized per strategy so each variable carries only what its
// protocol needs.
//
// Strategies 1, 2, 3 only store version_lock_, a versioned write lock:
//   bit 0      = locked by a writer (1) or free (0)
//   bits 1..63 = version: the global-clock value at the last commit (or, for
//                EagerOpt, the last abort) that wrote this variable.
// A committing writer stores (commit_version << 1), which unlocks the variable
// and publishes its new version in one atomic store.
template <Strategy S>
class VariableBase {
public:
    VariableBase() = default;
    VariableBase(const VariableBase&) = delete;
    VariableBase& operator=(const VariableBase&) = delete;

private:
    friend class TransactionContext<S>;
    std::atomic<std::uint64_t> version_lock_{0};
};

// Strategy 4 (EagerPess) only stores rw_lock_ (0 = free, >0 = readers, -1 = writer).
// It is `mutable` because read() takes the variable by const reference but
// still has to increment the reader count.
template <>
class VariableBase<Strategy::EagerPess> {
public:
    VariableBase() = default;
    VariableBase(const VariableBase&) = delete;
    VariableBase& operator=(const VariableBase&) = delete;

private:
    friend class TransactionContext<Strategy::EagerPess>;
    mutable std::atomic<std::int32_t> rw_lock_{0};
};

// One write-set entry: a variable this transaction has written.
//
// Lazy strategies (TL2, OSTM): buffer value + publish lambda (no undo).
// buffered_value answers read-your-own-writes inside the transaction (it is
// type-erased with std::any because the write set holds variables of any T);
// publish() copies the value into the real variable at commit.
// lock_acquired records whether this transaction currently holds the
// variable's write lock (TL2 takes it at commit, OSTM at the first write).
template <Strategy S>
struct PendingWrite {
    VariableBase<S>* target;
    std::any buffered_value;
    std::function<void()> publish;
    bool lock_acquired = false;
};

// Eager strategies (EagerOpt, EagerPess): undo lambda only (no std::any or publish).
// The new value is already in memory; undo() restores the value the variable
// had before this transaction's first write to it.
template <>
struct PendingWrite<Strategy::EagerOpt> {
    VariableBase<Strategy::EagerOpt>* target;
    std::function<void()> undo;
    bool lock_acquired = false;
};

template <>
struct PendingWrite<Strategy::EagerPess> {
    VariableBase<Strategy::EagerPess>* target;
    std::function<void()> undo;
    bool lock_acquired = false;
};

// Thrown from read()/write() when a conflict means the current attempt cannot
// succeed. atomic_run catches it, aborts and retries; it never reaches users.
struct TransactionConflict {};

// State of one in-flight transaction. Each thread owns one instance per
// strategy (see thread_context) and reuses it for every attempt.
// read()/write() are templates defined in atomic.hpp because they need the
// full stm::atomic<T, S> type; begin/commit/abort live in context.cpp.
template <Strategy S>
class TransactionContext {
public:
    // Start a new attempt: clean up any leftover state and, for the
    // optimistic-read strategies, snapshot the global version clock.
    void begin();

    // Transactional read/write of one variable. Throw TransactionConflict if
    // the access conflicts with another transaction.
    template <typename T>
    T read(const stm::atomic<T, S>& variable);

    template <typename T>
    void write(stm::atomic<T, S>& variable, T value);

    // Try to make the transaction's writes visible. Returns false if
    // validation fails (the caller then calls abort() and retries).
    bool commit();
    // Discard or roll back every write, release every lock this transaction
    // holds, and clear the read/write sets. Safe to call more than once.
    void abort() noexcept;

private:
    void reset() noexcept;

    // Optimistic-read strategies remember (variable, version seen) so commit
    // can re-check that nothing changed. EagerPess holds a read lock instead,
    // so it only needs the variable's address (to release the lock later).
    using ReadEntry = std::conditional_t<
        S == Strategy::EagerPess,
        const VariableBase<S>*,
        std::pair<const VariableBase<S>*, std::uint64_t>>;

    // Global clock value when the attempt began (unused by EagerPess). Reading
    // a variable whose version is newer than this means another transaction
    // committed to it after we started, so our snapshot may be inconsistent.
    std::uint64_t start_version_{0};
    // Flat vectors rather than hash maps: transactions touch only a handful of
    // variables, and a linear scan of a small contiguous array is faster.
    std::vector<ReadEntry> read_set_;
    std::vector<PendingWrite<S>> write_set_;
};

// The transaction currently running on this thread for strategy S, or null
// outside atomic_run. stm::atomic::load/store use it to find their context.
template <Strategy S>
inline thread_local TransactionContext<S>* active_transaction = nullptr;

// This thread's reusable context for strategy S (created on first use).
template <Strategy S>
inline TransactionContext<S>& thread_context() {
    thread_local TransactionContext<S> ctx;
    return ctx;
}

// Not used by any of the four strategies at the moment.
std::mutex& fallback_mutex();
// Shared version counter for TL2, OSTM and EagerOpt. Incremented once per
// committing write transaction (and per EagerOpt abort that held locks).
std::atomic<std::uint64_t>& global_version_clock();

// RAII guard that sets active_transaction<S> for the duration of one attempt
// and clears it when the attempt ends, including when an exception escapes.
template <Strategy S>
class ActiveTransactionGuard {
public:
    explicit ActiveTransactionGuard(TransactionContext<S>& tx) {
        if (active_transaction<S> != nullptr) {
            throw std::logic_error("nested STM transactions are not supported");
        }
        active_transaction<S> = &tx;
    }

    ~ActiveTransactionGuard() {
        active_transaction<S> = nullptr;
    }

    ActiveTransactionGuard(const ActiveTransactionGuard&) = delete;
    ActiveTransactionGuard& operator=(const ActiveTransactionGuard&) = delete;
};

}  // namespace detail
}  // namespace stm
