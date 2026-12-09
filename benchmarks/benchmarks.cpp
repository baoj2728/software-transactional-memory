#include "stm/stm.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

struct Config {
    std::string workload = "bank";  // "counter" or "bank"
    std::string mode = "stm";       // "stm", "coarse", or "fine"
    int threads = 4;
    int ops_per_thread = 50000;
    int num_objects = 64;           // Lower = higher contention
    int tx_size = 2;                // Variables touched per transaction
    int read_pct = 20;              // % of read-only transactions (0..100)
    bool csv = false;
};

struct Result {
    double elapsed_ms = 0.0;
    uint64_t total_ops = 0;
    uint64_t total_attempts = 0;

    double throughput_kops() const {
        return elapsed_ms > 0.0 ? (total_ops / elapsed_ms) : 0.0;
    }
    double abort_rate() const {
        return total_attempts > 0
                   ? 100.0 * static_cast<double>(total_attempts - total_ops) /
                         static_cast<double>(total_attempts)
                   : 0.0;
    }
};

// Pick k unique sorted indices in [0, n)
void pick_unique_indices(std::mt19937& rng, int n, int k, std::vector<int>& out) {
    out.clear();
    k = std::min(k, n);
    std::uniform_int_distribution<int> dist(0, n - 1);
    while (static_cast<int>(out.size()) < k) {
        int idx = dist(rng);
        if (std::find(out.begin(), out.end(), idx) == out.end()) {
            out.push_back(idx);
        }
    }
    std::sort(out.begin(), out.end());
}

// ============================================================================
// Workload 1: Shared Counters
// - Read-only tx: sums `tx_size` counters
// - Write tx: increments `tx_size` counters
// ============================================================================
Result run_counter_benchmark(const Config& cfg) {
    std::deque<stm::atomic<int64_t>> stm_counters;
    std::vector<int64_t> plain_counters(cfg.num_objects, 0);
    std::mutex coarse_mtx;
    std::deque<std::mutex> fine_mtxs;

    if (cfg.mode == "stm") {
        for (int i = 0; i < cfg.num_objects; ++i) stm_counters.emplace_back(0);
    } else if (cfg.mode == "fine") {
        for (int i = 0; i < cfg.num_objects; ++i) fine_mtxs.emplace_back();
    }

    std::atomic<uint64_t> total_attempts{0};
    std::atomic<int64_t> sink{0};  // Prevents dead-code elimination of reads
    std::vector<std::thread> workers;
    workers.reserve(cfg.threads);

    auto t0 = std::chrono::steady_clock::now();

    for (int t = 0; t < cfg.threads; ++t) {
        workers.emplace_back([&, t]() {
            std::mt19937 rng(1000 + t);
            std::uniform_int_distribution<int> pct_dist(0, 99);
            std::vector<int> idxs;
            idxs.reserve(cfg.tx_size);
            std::vector<std::unique_lock<std::mutex>> locks;
            locks.reserve(cfg.tx_size);

            uint64_t local_attempts = 0;
            int64_t local_sink = 0;

            for (int op = 0; op < cfg.ops_per_thread; ++op) {
                bool is_read = pct_dist(rng) < cfg.read_pct;
                pick_unique_indices(rng, cfg.num_objects, cfg.tx_size, idxs);

                if (cfg.mode == "stm") {
                    stm::atomic_run([&]() {
                        ++local_attempts;
                        if (is_read) {
                            int64_t sum = 0;
                            for (int idx : idxs) sum += stm_counters[idx].load();
                            local_sink += sum;
                        } else {
                            for (int idx : idxs) stm_counters[idx] += 1;
                        }
                    });
                } else if (cfg.mode == "coarse") {
                    ++local_attempts;
                    std::lock_guard<std::mutex> lock(coarse_mtx);
                    if (is_read) {
                        int64_t sum = 0;
                        for (int idx : idxs) sum += plain_counters[idx];
                        local_sink += sum;
                    } else {
                        for (int idx : idxs) plain_counters[idx] += 1;
                    }
                } else if (cfg.mode == "fine") {
                    ++local_attempts;
                    // `idxs` is already sorted & unique -> deadlock-free
                    for (int idx : idxs) locks.emplace_back(fine_mtxs[idx]);

                    if (is_read) {
                        int64_t sum = 0;
                        for (int idx : idxs) sum += plain_counters[idx];
                        local_sink += sum;
                    } else {
                        for (int idx : idxs) plain_counters[idx] += 1;
                    }

                    locks.clear();
                }
            }

            total_attempts.fetch_add(local_attempts, std::memory_order_relaxed);
            sink.fetch_add(local_sink, std::memory_order_relaxed);
        });
    }

    for (auto& w : workers) w.join();
    auto t1 = std::chrono::steady_clock::now();

    Result res;
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    res.total_ops = static_cast<uint64_t>(cfg.threads) * cfg.ops_per_thread;
    res.total_attempts = total_attempts.load();
    return res;
}

// ============================================================================
// Workload 2: Bank Account Transfers
// - Read-only tx: audits `tx_size` accounts (sums their balances)
// - Write tx: transfers funds from a rotating source account in `idxs` to
//   all other accounts in `idxs` (bidirectional, prevents draining to 0)
// ============================================================================
Result run_bank_benchmark(const Config& cfg) {
    constexpr int64_t kInitialBalance = 10000;
    const int tx_size = std::max(2, cfg.tx_size);

    std::deque<stm::atomic<int64_t>> stm_accts;
    std::vector<int64_t> plain_accts(cfg.num_objects, kInitialBalance);
    std::mutex coarse_mtx;
    std::deque<std::mutex> fine_mtxs;

    if (cfg.mode == "stm") {
        for (int i = 0; i < cfg.num_objects; ++i) stm_accts.emplace_back(kInitialBalance);
    } else if (cfg.mode == "fine") {
        for (int i = 0; i < cfg.num_objects; ++i) fine_mtxs.emplace_back();
    }

    std::atomic<uint64_t> total_attempts{0};
    std::atomic<int64_t> sink{0};
    std::vector<std::thread> workers;
    workers.reserve(cfg.threads);

    auto t0 = std::chrono::steady_clock::now();

    for (int t = 0; t < cfg.threads; ++t) {
        workers.emplace_back([&, t]() {
            std::mt19937 rng(2000 + t);
            std::uniform_int_distribution<int> pct_dist(0, 99);
            std::uniform_int_distribution<int64_t> amt_dist(1, 50);
            std::vector<int> idxs;
            idxs.reserve(tx_size);
            std::vector<std::unique_lock<std::mutex>> locks;
            locks.reserve(tx_size);

            uint64_t local_attempts = 0;
            int64_t local_sink = 0;

            for (int op = 0; op < cfg.ops_per_thread; ++op) {
                bool is_read = pct_dist(rng) < cfg.read_pct;
                int64_t amount = amt_dist(rng);
                pick_unique_indices(rng, cfg.num_objects, tx_size, idxs);

                // Rotate source position so transfers flow in both directions
                // while keeping `idxs` sorted for deadlock-free fine locking.
                size_t src_pos = static_cast<size_t>(op) % idxs.size();
                int src_idx = idxs[src_pos];
                int64_t total_out = amount * static_cast<int64_t>(idxs.size() - 1);

                if (cfg.mode == "stm") {
                    stm::atomic_run([&]() {
                        ++local_attempts;
                        if (is_read) {
                            int64_t sum = 0;
                            for (int idx : idxs) sum += stm_accts[idx].load();
                            local_sink += sum;
                        } else {
                            int64_t src_bal = stm_accts[src_idx].load();
                            if (src_bal >= total_out) {
                                stm_accts[src_idx].store(src_bal - total_out);
                                for (size_t i = 0; i < idxs.size(); ++i) {
                                    if (i == src_pos) continue;
                                    stm_accts[idxs[i]].store(stm_accts[idxs[i]].load() + amount);
                                }
                            }
                        }
                    });
                } else if (cfg.mode == "coarse") {
                    ++local_attempts;
                    std::lock_guard<std::mutex> lock(coarse_mtx);
                    if (is_read) {
                        int64_t sum = 0;
                        for (int idx : idxs) sum += plain_accts[idx];
                        local_sink += sum;
                    } else {
                        if (plain_accts[src_idx] >= total_out) {
                            plain_accts[src_idx] -= total_out;
                            for (size_t i = 0; i < idxs.size(); ++i) {
                                if (i == src_pos) continue;
                                plain_accts[idxs[i]] += amount;
                            }
                        }
                    }
                } else if (cfg.mode == "fine") {
                    ++local_attempts;
                    for (int idx : idxs) locks.emplace_back(fine_mtxs[idx]);

                    if (is_read) {
                        int64_t sum = 0;
                        for (int idx : idxs) sum += plain_accts[idx];
                        local_sink += sum;
                    } else {
                        if (plain_accts[src_idx] >= total_out) {
                            plain_accts[src_idx] -= total_out;
                            for (size_t i = 0; i < idxs.size(); ++i) {
                                if (i == src_pos) continue;
                                plain_accts[idxs[i]] += amount;
                            }
                        }
                    }

                    locks.clear();
                }
            }

            total_attempts.fetch_add(local_attempts, std::memory_order_relaxed);
            sink.fetch_add(local_sink, std::memory_order_relaxed);
        });
    }

    for (auto& w : workers) w.join();
    auto t1 = std::chrono::steady_clock::now();

    Result res;
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    res.total_ops = static_cast<uint64_t>(cfg.threads) * cfg.ops_per_thread;
    res.total_attempts = total_attempts.load();
    return res;
}

void print_usage(const char* prog) {
    std::cerr << "Usage: " << prog << " [options]\n"
              << "  --workload <counter|bank>  (default: bank)\n"
              << "  --mode <stm|coarse|fine>   (default: stm)\n"
              << "  --threads <N>              (default: 4)\n"
              << "  --ops <N>                  ops per thread (default: 50000)\n"
              << "  --objects <N>              number of counters/accounts (default: 64)\n"
              << "  --tx-size <N>              variables per tx (default: 2)\n"
              << "  --read-pct <0..100>        % read-only tx (default: 20)\n"
              << "  --csv                      output single CSV line\n";
}

int main(int argc, char** argv) {
    Config cfg;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                print_usage(argv[0]);
                std::exit(1);
            }
            return argv[++i];
        };

        if (arg == "--workload") cfg.workload = next();
        else if (arg == "--mode") cfg.mode = next();
        else if (arg == "--threads") cfg.threads = std::stoi(next());
        else if (arg == "--ops") cfg.ops_per_thread = std::stoi(next());
        else if (arg == "--objects") cfg.num_objects = std::stoi(next());
        else if (arg == "--tx-size") cfg.tx_size = std::stoi(next());
        else if (arg == "--read-pct") cfg.read_pct = std::stoi(next());
        else if (arg == "--csv") cfg.csv = true;
        else {
            print_usage(argv[0]);
            return 1;
        }
    }

    Result res = (cfg.workload == "counter") ? run_counter_benchmark(cfg)
                                             : run_bank_benchmark(cfg);

    if (cfg.csv) {
        std::cout << cfg.workload << "," << cfg.mode << "," << cfg.threads << ","
                  << cfg.num_objects << "," << cfg.tx_size << "," << cfg.read_pct << ","
                  << std::fixed << std::setprecision(2) << res.elapsed_ms << ","
                  << res.throughput_kops() << "," << res.abort_rate() << "\n";
    } else {
        std::cout << "Workload: " << cfg.workload
                  << " | Mode: " << cfg.mode
                  << " | Threads: " << cfg.threads
                  << " | Objects: " << cfg.num_objects
                  << " | TxSize: " << cfg.tx_size
                  << " | Read%: " << cfg.read_pct << "\n"
                  << std::fixed << std::setprecision(2)
                  << "  Elapsed:    " << res.elapsed_ms << " ms\n"
                  << "  Throughput: " << res.throughput_kops() << " kops/s\n"
                  << "  Abort Rate: " << res.abort_rate() << " %\n";
    }
    return 0;
}