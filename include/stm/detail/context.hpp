#pragma once

#include <any>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

namespace stm {

enum class Strategy {
    TL2,        // 1. Lazy versioning, optimistic reads, optimistic writes
    OSTM,       // 2. Lazy versioning, optimistic reads, pessimistic writes
    EagerOpt,   // 3. Eager versioning, optimistic reads, pessimistic writes
    EagerPess,  // 4. Eager versioning, pessimistic reads, pessimistic writes
};

void set_strategy(Strategy s) noexcept;
Strategy get_strategy() noexcept;

template <typename T>
class atomic;

namespace detail {

// All transactional variables share the same synchronization metadata.
// - version_lock_: bit 0 is the write lock bit, bits 1..63 are the committed version.
// - rw_lock_: used by EagerPess (0 = unlocked, >0 = reader count, -1 = write-locked).
class VariableBase {
public:
    VariableBase() = default;
    VariableBase(const VariableBase&) = delete;
    VariableBase& operator=(const VariableBase&) = delete;

private:
    friend class TransactionContext;
    std::atomic<std::uint64_t> version_lock_{0};
    mutable std::atomic<std::int32_t> rw_lock_{0};
};

struct PendingWrite {
    VariableBase* target;
    std::any buffered_value;
    std::function<void()> publish;
    std::function<void()> undo;

    bool lock_acquired = false;
};

struct TransactionConflict {};

class TransactionContext {
public:
    void begin();

    template <typename T>
    T read(const stm::atomic<T>& variable);

    template <typename T>
    void write(stm::atomic<T>& variable, T value);

    bool commit();
    void abort() noexcept;

private:
    void reset() noexcept;

    Strategy strategy_{Strategy::TL2};
    std::uint64_t start_version_{0};
    std::vector<std::pair<const VariableBase*, std::uint64_t>> read_set_;
    std::vector<PendingWrite> write_set_;
};

// The pointer is independent for each OS thread.
extern thread_local TransactionContext* active_transaction;

// Reusable per-thread context to avoid per-transaction heap allocations.
TransactionContext& thread_context();

// Used only by the first, coarse-grained-lock implementation.
std::mutex& fallback_mutex();
std::atomic<std::uint64_t>& global_version_clock();

class ActiveTransactionGuard {
public:
    explicit ActiveTransactionGuard(TransactionContext& tx);
    ~ActiveTransactionGuard();

    ActiveTransactionGuard(const ActiveTransactionGuard&) = delete;
    ActiveTransactionGuard& operator=(const ActiveTransactionGuard&) = delete;
};

}  // namespace detail
}  // namespace stm