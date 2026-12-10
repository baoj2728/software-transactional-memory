#pragma once

#include "stm/atomic.hpp"

#include <cstdint>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>

namespace stm {

namespace detail {

inline void backoff(std::uint32_t aborts) noexcept {
    thread_local std::uint32_t rng = 0x9e3779b9u ^ static_cast<std::uint32_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;

    const std::uint32_t shift = aborts < 10 ? aborts : 10;
    const std::uint32_t max_spins = 16u << shift;
    const std::uint32_t spins = rng & (max_spins - 1);

    if (aborts >= 8) {
        std::this_thread::yield();
        return;
    }
    for (std::uint32_t i = 0; i < spins; ++i) {
#if defined(__x86_64__) || defined(_M_X64)
        __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
        __asm__ __volatile__("yield");
#endif
    }
}

}  // namespace detail

template <Strategy S = Strategy::TL2, typename Fn>
void atomic_run(Fn&& body) {
    static_assert(std::is_void_v<std::invoke_result_t<Fn&>>,
                  "initial atomic_run supports void callables only");

    if (detail::active_transaction<S> != nullptr) {
        throw std::logic_error("nested STM transactions are not supported");
    }

    detail::TransactionContext<S>& tx = detail::thread_context<S>();
    std::uint32_t aborts = 0;

    while (true) {
        tx.begin();
        detail::ActiveTransactionGuard<S> scope(tx);
        try {
            std::invoke(body);
            if (tx.commit()) return;
            tx.abort();
        } catch (const detail::TransactionConflict&) {
            tx.abort();
        } catch (...) {
            tx.abort();
            throw;
        }
        detail::backoff(++aborts);
    }
}

}  // namespace stm