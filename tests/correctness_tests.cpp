// Correctness suite: runs the same 7 tests against each of the four STM
// strategies. Tests 1-4 are single-threaded API checks; tests 5-7 are
// multi-threaded stress tests of atomicity and isolation. Exits with status 1
// and prints "FAIL: ..." on the first failed check.
//
// Build and run:  cmake -S . -B build && cmake --build build && ./build/correctness_tests
#include "stm/stm.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        std::exit(1);
    }
}

// User exception thrown from inside a transaction to force a rollback.
struct ForcedAbort {};

// xorshift64* PRNG: cheap, per-thread, deterministic for a given seed.
inline std::uint64_t next_rand(std::uint64_t& s) {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    return s * 0x2545F4914F6CDD1DULL;
}

template <stm::Strategy S>
void run_suite(const std::string& name) {
    // 1. Basic load / store / arithmetic operators
    {
        stm::atomic<int, S> a{10};
        stm::atomic<int, S> b{20};
        int observed = 0;
        stm::atomic_run<S>([&]() {
            a += 5;
            b -= 3;
            observed = a.load() + b.load();
        });
        check(observed == 32, name + ": basic arithmetic");
    }

    // 2. Read-your-own-writes & repeated writes to same variable
    {
        stm::atomic<int, S> x{1};
        int r1 = 0, r2 = 0, r3 = 0;
        stm::atomic_run<S>([&]() {
            r1 = x.load();
            x.store(42);
            r2 = x.load();
            x.store(99);
            r3 = x.load();
        });
        int final_val = 0;
        stm::atomic_run<S>([&]() { final_val = x.load(); });
        check(r1 == 1 && r2 == 42 && r3 == 99 && final_val == 99,
              name + ": read-your-own-writes");
    }

    // 3. Rollback on exception (verifies eager undo log & lock release)
    // x is written twice, so eager strategies must undo in reverse order to
    // end up with 100 rather than 555. Reading x and y afterwards also checks
    // that the aborted transaction released its locks.
    {
        stm::atomic<int, S> x{100};
        stm::atomic<int, S> y{200};
        bool caught = false;
        try {
            stm::atomic_run<S>([&]() {
                x.store(555);
                x.store(777);
                y.store(888);
                throw ForcedAbort{};
            });
        } catch (const ForcedAbort&) {
            caught = true;
        }
        int fx = 0, fy = 0;
        stm::atomic_run<S>([&]() {
            fx = x.load();
            fy = y.load();
        });
        check(caught && fx == 100 && fy == 200, name + ": rollback on exception");
    }

    // 4. API guards (outside transaction & nested transaction)
    {
        stm::atomic<int, S> x{5};
        bool threw_load = false, threw_store = false, threw_nested = false;
        try {
            (void)x.load();
        } catch (const std::logic_error&) {
            threw_load = true;
        }
        try {
            x.store(6);
        } catch (const std::logic_error&) {
            threw_store = true;
        }
        try {
            stm::atomic_run<S>([&]() {
                stm::atomic_run<S>([&]() { x.store(7); });
            });
        } catch (const std::logic_error&) {
            threw_nested = true;
        }
        check(threw_load && threw_store && threw_nested, name + ": API guard errors");
    }

    // 5. Multi-threaded bank conservation invariant
    // 8 threads move 1 unit between random pairs of accounts. Any lost or
    // partially applied transfer would change the total.
    {
        constexpr int kThreads = 8;
        constexpr int kAccounts = 16;
        constexpr int kInitial = 1000;
        constexpr int kTransfers = 5000;

        std::vector<std::unique_ptr<stm::atomic<std::int64_t, S>>> acct;
        for (int i = 0; i < kAccounts; ++i) {
            acct.push_back(std::make_unique<stm::atomic<std::int64_t, S>>(kInitial));
        }

        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t]() {
                std::uint64_t rng = 0x123456789abcdef0ULL ^ (static_cast<std::uint64_t>(t + 1) * 997);
                for (int i = 0; i < kTransfers; ++i) {
                    int a = static_cast<int>(next_rand(rng) % kAccounts);
                    int b = static_cast<int>(next_rand(rng) % kAccounts);
                    if (a == b) b = (b + 1) % kAccounts;
                    stm::atomic_run<S>([&]() {
                        std::int64_t va = acct[a]->load();
                        std::int64_t vb = acct[b]->load();
                        acct[a]->store(va - 1);
                        acct[b]->store(vb + 1);
                    });
                }
            });
        }
        for (auto& th : threads) th.join();

        std::int64_t sum = 0;
        for (int i = 0; i < kAccounts; ++i) {
            stm::atomic_run<S>([&]() { sum += acct[i]->load(); });
        }
        check(sum == static_cast<std::int64_t>(kAccounts) * kInitial, name + ": bank conservation");
    }

    // 6. Multi-threaded counter exactness
    // Each transaction increments two of 4 heavily contended counters, so the
    // final total must be exactly threads * ops * 2 (no lost updates).
    {
        constexpr int kThreads = 8;
        constexpr int kCounters = 4;
        constexpr int kOps = 5000;

        std::vector<std::unique_ptr<stm::atomic<std::int64_t, S>>> counters;
        for (int i = 0; i < kCounters; ++i) {
            counters.push_back(std::make_unique<stm::atomic<std::int64_t, S>>(0));
        }

        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t]() {
                std::uint64_t rng = 0xfedcba9876543210ULL ^ (static_cast<std::uint64_t>(t + 1) * 131);
                for (int i = 0; i < kOps; ++i) {
                    int a = static_cast<int>(next_rand(rng) % kCounters);
                    int b = (a + 1) % kCounters;
                    stm::atomic_run<S>([&]() {
                        counters[a]->store(counters[a]->load() + 1);
                        counters[b]->store(counters[b]->load() + 1);
                    });
                }
            });
        }
        for (auto& th : threads) th.join();

        std::int64_t total = 0;
        for (int i = 0; i < kCounters; ++i) {
            stm::atomic_run<S>([&]() { total += counters[i]->load(); });
        }
        check(total == static_cast<std::int64_t>(kThreads) * kOps * 2, name + ": counter exactness");
    }

    // 7. Snapshot consistency & no speculative dirty reads on abort (ABA stress test)
    // Writers keep a == b, alternating between committing a new positive value
    // and writing -999 to both and then aborting. Readers must always see
    // a == b and never a negative value: seeing -999 would mean a reader
    // observed a rolled-back speculative write (the EagerOpt ABA bug), and
    // a != b would mean a torn snapshot.
    {
        constexpr int kWriters = 4;
        constexpr int kReaders = 4;
        constexpr int kIters = 10000;

        stm::atomic<std::int64_t, S> a{0};
        stm::atomic<std::int64_t, S> b{0};
        std::atomic<bool> done{false};
        std::atomic<bool> violation{false};

        std::vector<std::thread> readers;
        for (int r = 0; r < kReaders; ++r) {
            readers.emplace_back([&]() {
                while (!done.load(std::memory_order_acquire)) {
                    std::int64_t va = 0, vb = 0;
                    stm::atomic_run<S>([&]() {
                        va = a.load();
                        vb = b.load();
                    });
                    if (va != vb || va < 0 || vb < 0) {
                        violation.store(true, std::memory_order_relaxed);
                    }
                }
            });
        }

        std::vector<std::thread> writers;
        for (int w = 0; w < kWriters; ++w) {
            writers.emplace_back([&, w]() {
                for (int i = 1; i <= kIters; ++i) {
                    if (i % 2 == 0) {
                        // Speculatively write negative sentinels, then abort via exception.
                        try {
                            stm::atomic_run<S>([&]() {
                                a.store(-999);
                                b.store(-999);
                                throw ForcedAbort{};
                            });
                        } catch (const ForcedAbort&) {
                        }
                    } else {
                        std::int64_t v = static_cast<std::int64_t>(w) * kIters + i;
                        stm::atomic_run<S>([&]() {
                            a.store(v);
                            b.store(v);
                        });
                    }
                }
            });
        }

        for (auto& w : writers) w.join();
        done.store(true, std::memory_order_release);
        for (auto& r : readers) r.join();

        check(!violation.load(), name + ": snapshot consistency / no dirty reads");
    }

    std::cout << "PASS: " << name << " (all 7 tests)\n";
}

}  // namespace

int main() {
    run_suite<stm::Strategy::TL2>("TL2");
    run_suite<stm::Strategy::OSTM>("OSTM");
    run_suite<stm::Strategy::EagerOpt>("EagerOpt");
    run_suite<stm::Strategy::EagerPess>("EagerPess");
    std::cout << "All STM strategy correctness tests passed.\n";
    return 0;
}