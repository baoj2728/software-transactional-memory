#pragma once

#include "stm/detail/context.hpp"

#include <atomic>
#include <stdexcept>
#include <type_traits>

namespace stm {

template <typename T, Strategy S>
class atomic final : public detail::VariableBase<S> {
    static_assert(std::is_trivially_copyable_v<T>,
                  "stm::atomic<T> requires a trivially copyable T");

public:
    explicit atomic(T initial) : value_(initial) {}

    atomic(const atomic&) = delete;
    atomic& operator=(const atomic&) = delete;

    T load() const {
        if (detail::active_transaction<S> == nullptr) {
            throw std::logic_error("stm::atomic::load requires atomic_run");
        }
        return detail::active_transaction<S>->read(*this);
    }

    void store(T value) {
        if (detail::active_transaction<S> == nullptr) {
            throw std::logic_error("stm::atomic::store requires atomic_run");
        }
        detail::active_transaction<S>->write(*this, value);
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
    friend class detail::TransactionContext<S>;
    std::atomic<T> value_;
};

template <Strategy S>
template <typename T>
T detail::TransactionContext<S>::read(const stm::atomic<T, S>& variable) {
    if constexpr (S == Strategy::EagerPess) {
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
        for (const auto& entry : write_set_) {
            if (entry.target == &variable) {
                if constexpr (S == Strategy::EagerOpt) {
                    return variable.value_.load(std::memory_order_relaxed);
                } else {
                    return std::any_cast<T>(entry.buffered_value);
                }
            }
        }

        uint64_t before = variable.version_lock_.load(std::memory_order_acquire);

        if (before & 1ULL) {
            throw detail::TransactionConflict{};
        }

        if ((before >> 1) > start_version_) {
            throw detail::TransactionConflict{};
        }

        const T value = variable.value_.load(std::memory_order_acquire);
        uint64_t after = variable.version_lock_.load(std::memory_order_acquire);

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
}

template <Strategy S>
template <typename T>
void detail::TransactionContext<S>::write(stm::atomic<T, S>& variable, T value) {
    if constexpr (S == Strategy::EagerPess) {
        for (auto& entry : write_set_) {
            if (entry.target == &variable) {
                variable.value_.store(value, std::memory_order_relaxed);
                return;
            }
        }

        bool upgraded = false;
        for (size_t i = 0; i < read_set_.size(); ++i) {
            if (read_set_[i] == &variable) {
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
        for (auto& entry : write_set_) {
            if (entry.target == &variable) {
                if constexpr (S == Strategy::EagerOpt) {
                    variable.value_.store(value, std::memory_order_release);
                } else {
                    entry.buffered_value = value;
                    entry.publish = [&variable, value]() noexcept {
                        variable.value_.store(value, std::memory_order_relaxed);
                    };
                }
                return;
            }
        }

        if constexpr (S == Strategy::TL2) {
            write_set_.push_back(detail::PendingWrite<S>{
                &variable,
                std::any(value),
                [&variable, value]() noexcept {
                    variable.value_.store(value, std::memory_order_relaxed);
                },
                false
            });
        } else {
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
                write_set_.push_back(detail::PendingWrite<S>{
                    &variable,
                    std::any(value),
                    [&variable, value]() noexcept {
                        variable.value_.store(value, std::memory_order_relaxed);
                    },
                    true
                });
            } else {  // Strategy::EagerOpt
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