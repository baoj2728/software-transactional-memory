#include "stm/stm.hpp"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

// 1. Single-threaded basic operations & read-your-own-writes
void test_single_threaded_ryow() {
    stm::atomic<int> x(10);
    stm::atomic<int> y(20);

    stm::atomic_run([&]() {
        assert(x.load() == 10);
        x.store(42);
        assert(x.load() == 42);  // Read-your-own-write
        y += x.load();
        assert(y.load() == 62);
    });

    int final_x = 0, final_y = 0;
    stm::atomic_run([&]() {
        final_x = x;
        final_y = y;
    });

    assert(final_x == 42);
    assert(final_y == 62);
    std::cout << "[PASS] test_single_threaded_ryow\n";
}

// 2. API guardrails: out-of-transaction access & nested transactions
void test_api_guardrails() {
    stm::atomic<int> x(5);

    bool threw_load = false;
    try {
        (void)x.load();
    } catch (const std::logic_error&) {
        threw_load = true;
    }
    assert(threw_load);

    bool threw_store = false;
    try {
        x.store(10);
    } catch (const std::logic_error&) {
        threw_store = true;
    }
    assert(threw_store);

    bool threw_nested = false;
    try {
        stm::atomic_run([&]() {
            stm::atomic_run([&]() {
                x.store(20);
            });
        });
    } catch (const std::logic_error&) {
        threw_nested = true;
    }
    assert(threw_nested);

    std::cout << "[PASS] test_api_guardrails\n";
}

// 3. Exception safety: user exception aborts transaction without publishing writes
void test_exception_rollback() {
    stm::atomic<int> x(100);
    stm::atomic<int> y(200);

    bool caught = false;
    try {
        stm::atomic_run([&]() {
            x.store(999);
            y.store(888);
            throw std::runtime_error("intentional abort");
        });
    } catch (const std::runtime_error&) {
        caught = true;
    }
    assert(caught);

    int fx = 0, fy = 0;
    stm::atomic_run([&]() {
        fx = x.load();
        fy = y.load();
    });
    assert(fx == 100);
    assert(fy == 200);
    std::cout << "[PASS] test_exception_rollback\n";
}

// 4. Multithreaded shared counter (atomicity under high contention)
void test_shared_counter() {
    constexpr int kNumThreads = 8;
    constexpr int kItersPerThread = 5000;
    stm::atomic<int> counter(0);

    std::vector<std::thread> threads;
    threads.reserve(kNumThreads);

    for (int t = 0; t < kNumThreads; ++t) {
        threads.emplace_back([&]() {
            for (int i = 0; i < kItersPerThread; ++i) {
                stm::atomic_run([&]() {
                    counter += 1;
                });
            }
        });
    }

    for (auto& th : threads) th.join();

    int final_val = 0;
    stm::atomic_run([&]() { final_val = counter.load(); });
    assert(final_val == kNumThreads * kItersPerThread);
    std::cout << "[PASS] test_shared_counter (final=" << final_val << ")\n";
}

// 5. Bank transfers + concurrent auditors (isolation & snapshot consistency)
void test_bank_transfers() {
    constexpr int kNumAccounts = 16;
    constexpr int kInitialBalance = 1000;
    constexpr int kExpectedTotal = kNumAccounts * kInitialBalance;
    constexpr int kTransferThreads = 6;
    constexpr int kAuditorThreads = 2;
    constexpr int kTransfersPerThread = 2000;

    std::vector<std::unique_ptr<stm::atomic<int>>> accounts;
    accounts.reserve(kNumAccounts);
    for (int i = 0; i < kNumAccounts; ++i) {
        accounts.push_back(std::make_unique<stm::atomic<int>>(kInitialBalance));
    }

    std::atomic<bool> done{false};
    std::vector<std::thread> workers;
    std::vector<std::thread> auditors;

    // Transfer threads
    for (int t = 0; t < kTransferThreads; ++t) {
        workers.emplace_back([&, t]() {
            std::mt19937 rng(12345 + t);
            std::uniform_int_distribution<int> acct_dist(0, kNumAccounts - 1);
            std::uniform_int_distribution<int> amt_dist(1, 50);

            for (int i = 0; i < kTransfersPerThread; ++i) {
                int from = acct_dist(rng);
                int to = acct_dist(rng);
                if (from == to) continue;
                int amount = amt_dist(rng);

                stm::atomic_run([&]() {
                    int bal = accounts[from]->load();
                    if (bal >= amount) {
                        accounts[from]->store(bal - amount);
                        accounts[to]->store(accounts[to]->load() + amount);
                    }
                });
            }
        });
    }

    // Auditor threads continuously check that total money is conserved
    for (int a = 0; a < kAuditorThreads; ++a) {
        auditors.emplace_back([&]() {
            while (!done.load(std::memory_order_relaxed)) {
                int total = 0;
                stm::atomic_run([&]() {
                    total = 0;
                    for (int i = 0; i < kNumAccounts; ++i) {
                        total += accounts[i]->load();
                    }
                });
                assert(total == kExpectedTotal);
            }
        });
    }

    for (auto& th : workers) th.join();
    done.store(true, std::memory_order_relaxed);
    for (auto& th : auditors) th.join();

    // Final audit
    int final_total = 0;
    stm::atomic_run([&]() {
        for (int i = 0; i < kNumAccounts; ++i) {
            final_total += accounts[i]->load();
        }
    });
    assert(final_total == kExpectedTotal);
    std::cout << "[PASS] test_bank_transfers (total=" << final_total << ")\n";
}

// 6. Disjoint + overlapping swaps (tests multi-variable write sets & lock release)
void test_concurrent_swaps() {
    constexpr int kSize = 8;
    constexpr int kNumThreads = 8;
    constexpr int kIters = 3000;

    std::vector<std::unique_ptr<stm::atomic<int>>> arr;
    for (int i = 0; i < kSize; ++i) {
        arr.push_back(std::make_unique<stm::atomic<int>>(i));
    }

    std::vector<std::thread> threads;
    for (int t = 0; t < kNumThreads; ++t) {
        threads.emplace_back([&, t]() {
            std::mt19937 rng(999 + t);
            std::uniform_int_distribution<int> dist(0, kSize - 1);
            for (int i = 0; i < kIters; ++i) {
                int a = dist(rng);
                int b = dist(rng);
                if (a == b) continue;
                stm::atomic_run([&]() {
                    int va = arr[a]->load();
                    int vb = arr[b]->load();
                    arr[a]->store(vb);
                    arr[b]->store(va);
                });
            }
        });
    }

    for (auto& th : threads) th.join();

    // Verify the array is still a permutation of 0..kSize-1
    std::vector<bool> seen(kSize, false);
    stm::atomic_run([&]() {
        for (int i = 0; i < kSize; ++i) {
            int v = arr[i]->load();
            assert(v >= 0 && v < kSize);
            assert(!seen[v]);
            seen[v] = true;
        }
    });
    std::cout << "[PASS] test_concurrent_swaps\n";
}

int main() {
    test_single_threaded_ryow();
    test_api_guardrails();
    test_exception_rollback();
    test_shared_counter();
    test_bank_transfers();
    test_concurrent_swaps();
    std::cout << "All correctness tests passed!\n";
    return 0;
}
