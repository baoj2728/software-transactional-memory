// Public entry point of the STM library.
//
// Usage:
//
//     stm::atomic<int> x{0};                 // defaults to Strategy::TL2
//     stm::atomic_run([&] { x += 1; });      // body runs atomically, retried on conflict
//
// To pick another protocol, give the strategy on both the variables and the call:
//
//     stm::atomic<int, stm::Strategy::EagerPess> y{0};
//     stm::atomic_run<stm::Strategy::EagerPess>([&] { y += 1; });
//
// The strategy is a compile-time template parameter, so each protocol gets its own
// specialized code with no runtime dispatch. Variables of one strategy can only be
// accessed inside an atomic_run of the same strategy.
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

// Randomized exponential backoff, called after each aborted attempt so that
// conflicting transactions stop retrying in lockstep (livelock).
//
// `aborts` is how many times this transaction has failed so far. For the first
// 7 failures the thread busy-waits for a random number of spins in
// [0, 16 << aborts), using the CPU's spin-wait hint (PAUSE on x86, YIELD on ARM).
// From the 8th failure on it gives up its time slice instead, which matters when
// there are more threads than cores: a preempted lock holder can only make
// progress if the spinning threads let the OS schedule it.
inline void backoff(std::uint32_t aborts) noexcept {
    // Per-thread xorshift32 RNG, seeded from the thread id so threads back off
    // by different amounts.
    thread_local std::uint32_t rng = 0x9e3779b9u ^ static_cast<std::uint32_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;

    // Window doubles per abort (capped at 16 << 10); max_spins is a power of
    // two, so masking picks a uniform value in [0, max_spins).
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

// Runs `body` as one atomic transaction using protocol S, retrying until it
// commits.
//
// - A conflict (detail::TransactionConflict thrown by a read or write, or a
//   failed commit) aborts the attempt, backs off and re-runs `body` from the
//   start. `body` may therefore run several times, so it should only have side
//   effects on stm::atomic variables (or on locals it resets each run).
// - Any other exception thrown by `body` aborts the transaction (all of its
//   writes are discarded or rolled back) and is re-thrown to the caller
//   without retrying.
// - Nesting atomic_run calls of the same strategy is not supported and throws
//   std::logic_error.
template <Strategy S = Strategy::TL2, typename Fn>
void atomic_run(Fn&& body) {
    static_assert(std::is_void_v<std::invoke_result_t<Fn&>>,
                  "initial atomic_run supports void callables only");

    if (detail::active_transaction<S> != nullptr) {
        throw std::logic_error("nested STM transactions are not supported");
    }

    // One reusable context per thread and strategy: its read/write-set vectors
    // keep their capacity between transactions, so no allocation per attempt.
    detail::TransactionContext<S>& tx = detail::thread_context<S>();
    std::uint32_t aborts = 0;

    while (true) {
        tx.begin();
        // Publishes `tx` as this thread's active transaction so that
        // stm::atomic::load/store can find it; cleared again when the guard
        // goes out of scope at the end of each attempt (even on exceptions).
        detail::ActiveTransactionGuard<S> scope(tx);
        try {
            std::invoke(body);
            if (tx.commit()) return;
            tx.abort();  // commit-time validation failed
        } catch (const detail::TransactionConflict&) {
            tx.abort();  // conflict detected during a read or write
        } catch (...) {
            tx.abort();  // user exception: roll back, then let it propagate
            throw;
        }
        detail::backoff(++aborts);
    }
}

}  // namespace stm
