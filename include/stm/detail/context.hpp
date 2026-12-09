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

// Strategies 1, 2, 3 only store version_lock_.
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

// Lazy strategies (TL2, OSTM): buffer value + publish lambda (no undo).
template <Strategy S>
struct PendingWrite {
    VariableBase<S>* target;
    std::any buffered_value;
    std::function<void()> publish;
    bool lock_acquired = false;
};

// Eager strategies (EagerOpt, EagerPess): undo lambda only (no std::any or publish).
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

struct TransactionConflict {};

template <Strategy S>
class TransactionContext {
public:
    void begin();

    template <typename T>
    T read(const stm::atomic<T, S>& variable);

    template <typename T>
    void write(stm::atomic<T, S>& variable, T value);

    bool commit();
    void abort() noexcept;

private:
    void reset() noexcept;

    using ReadEntry = std::conditional_t<
        S == Strategy::EagerPess,
        const VariableBase<S>*,
        std::pair<const VariableBase<S>*, std::uint64_t>>;

    std::uint64_t start_version_{0};
    std::vector<ReadEntry> read_set_;
    std::vector<PendingWrite<S>> write_set_;
};

template <Strategy S>
inline thread_local TransactionContext<S>* active_transaction = nullptr;

template <Strategy S>
inline TransactionContext<S>& thread_context() {
    thread_local TransactionContext<S> ctx;
    return ctx;
}

std::mutex& fallback_mutex();
std::atomic<std::uint64_t>& global_version_clock();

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