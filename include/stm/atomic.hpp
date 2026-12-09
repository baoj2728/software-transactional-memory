#pragma once

#include "stm/detail/context.hpp"

#include <atomic>
#include <stdexcept>
#include <type_traits>

namespace stm {

template <typename T>
class atomic final : public detail::VariableBase {
    static_assert(std::is_trivially_copyable_v<T>,
                  "stm::atomic<T> requires a trivially copyable T");

public:
    explicit atomic(T initial) : value_(initial) {}

    atomic(const atomic&) = delete;
    atomic& operator=(const atomic&) = delete;

    T load() const {
        if (detail::active_transaction == nullptr) {
            throw std::logic_error("stm::atomic::load requires atomic_run");
        }
        return detail::active_transaction->read(*this);
    }

    void store(T value) {
        if (detail::active_transaction == nullptr) {
            throw std::logic_error("stm::atomic::store requires atomic_run");
        }
        detail::active_transaction->write(*this, value);
    }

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
    friend class detail::TransactionContext;
    std::atomic<T> value_;
};

template <typename T>
T detail::TransactionContext::read(const stm::atomic<T>& variable) {
    // Strategy 4: Eager versioning, pessimistic reads & writes.
    if (strategy_ == Strategy::EagerPess) {
        for (const auto& entry : write_set_) {
            if (entry.target == &variable) {
                return variable.value_.load();
            }
        }
        for (const auto& [addr, _] : read_set_) {
            if (addr == &variable) {
                return variable.value_.load();
            }
        }
        std::int32_t cur = variable.rw_lock_.load(std::memory_order_acquire);
        while (true) {
            if (cur < 0) {
                throw detail::TransactionConflict{};
            }
            if (variable.rw_lock_.compare_exchange_weak(
                    cur, cur + 1, std::memory_order_acquire, std::memory_order_relaxed)) {
                read_set_.emplace_back(&variable, 0);
                break;
            }
        }
        return variable.value_.load();
    }

    // Strategies 1, 2, 3: Optimistic reads.
    for (const auto& entry : write_set_) {
        if (entry.target == &variable) {
            if (strategy_ == Strategy::EagerOpt) {
                return variable.value_.load();
            }
            return std::any_cast<T>(entry.buffered_value);
        }
    }

    uint64_t before = variable.version_lock_.load();

    if (before & 1ULL) {
        throw detail::TransactionConflict{};
    }

    if ((before >> 1) > start_version_) {
        throw detail::TransactionConflict{};
    }

    const T value = variable.value_.load();
    uint64_t after = variable.version_lock_.load();

    if (before != after) {
        throw detail::TransactionConflict{};
    }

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

template <typename T>
void detail::TransactionContext::write(stm::atomic<T>& variable, T value) {
    // Strategy 4: Eager versioning, pessimistic reads & writes.
    if (strategy_ == Strategy::EagerPess) {
        for (auto& entry : write_set_) {
            if (entry.target == &variable) {
                variable.value_.store(value);
                return;
            }
        }

        // Check if we already hold a shared read lock and need to upgrade.
        bool upgraded = false;
        for (size_t i = 0; i < read_set_.size(); ++i) {
            if (read_set_[i].first == &variable) {
                std::int32_t expected = 1;
                if (!variable.rw_lock_.compare_exchange_strong(
                        expected, -1, std::memory_order_acquire, std::memory_order_relaxed)) {
                    throw detail::TransactionConflict{};
                }
                read_set_[i] = read_set_.back();
                read_set_.pop_back();
                upgraded = true;
                break;
            }
        }

        if (!upgraded) {
            std::int32_t expected = 0;
            if (!variable.rw_lock_.compare_exchange_strong(
                    expected, -1, std::memory_order_acquire, std::memory_order_relaxed)) {
                throw detail::TransactionConflict{};
            }
        }

        const T old_value = variable.value_.load();
        write_set_.push_back(detail::PendingWrite{
            &variable,
            {},
            {},
            [&variable, old_value]() noexcept { variable.value_.store(old_value); },
            true
        });
        variable.value_.store(value);
        return;
    }

    // Check if already in write_set_ (Strategies 1, 2, 3).
    for (auto& entry : write_set_) {
        if (entry.target == &variable) {
            if (strategy_ == Strategy::EagerOpt) {
                variable.value_.store(value);
            } else {
                entry.buffered_value = value;
                entry.publish = [&variable, value]() noexcept { variable.value_.store(value); };
            }
            return;
        }
    }

    // Strategy 1 (TL2): Lazy versioning, optimistic writes.
    if (strategy_ == Strategy::TL2) {
        write_set_.push_back(detail::PendingWrite{
            &variable,
            std::any(value),
            [&variable, value]() noexcept { variable.value_.store(value); },
            {},
            false
        });
        return;
    }

    // Strategies 2 (OSTM) & 3 (EagerOpt): Pessimistic write lock acquisition.
    uint64_t expected = variable.version_lock_.load();
    if (expected & 1ULL) {
        throw detail::TransactionConflict{};
    }
    if (!variable.version_lock_.compare_exchange_strong(expected, expected | 1ULL)) {
        throw detail::TransactionConflict{};
    }

    if (strategy_ == Strategy::OSTM) {
        write_set_.push_back(detail::PendingWrite{
            &variable,
            std::any(value),
            [&variable, value]() noexcept { variable.value_.store(value); },
            {},
            true
        });
    } else {  // Strategy::EagerOpt
        const T old_value = variable.value_.load();
        write_set_.push_back(detail::PendingWrite{
            &variable,
            {},
            {},
            [&variable, old_value]() noexcept { variable.value_.store(old_value); },
            true
        });
        variable.value_.store(value);
    }
}

}  // namespace stm