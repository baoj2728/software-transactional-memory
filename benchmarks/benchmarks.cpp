// Benchmark driver: runs one configuration of one mode and prints a single CSV
// row. A sweep script calls it once per (configuration, mode, trial).
//
// Workloads, over `objects` shared int64 values that all start at 1000:
//   bank    - each write transaction subtracts 1 from half of its tx_size
//             objects and adds 1 to the other half (total is conserved).
//   counter - each write transaction increments all of its tx_size objects.
// In both, read_pct percent of transactions are read-only (they sum their
// objects). Each transaction picks tx_size distinct objects at random.
//
// Modes: tl2 (alias: stm), ostm, eager_opt, eager_pess run the STM library;
// coarse uses one global std::mutex; fine uses one std::mutex per object.
//
// Example:
//   ./benchmarks --workload bank --mode tl2 --threads 8 --objects 256 \
//                --tx-size 2 --read-pct 20 --ops 50000 --trial 1
// Output columns:
//   sweep,workload,mode,threads,objects,tx_size,read_pct,trial,elapsed_ms,kops_s,abort_pct
#include "stm/stm.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// One benchmark configuration; every field can be set from the command line.
struct Config {
    std::string sweep = "manual";    // label copied into the CSV (which sweep this run belongs to)
    std::string workload = "bank";   // bank | counter
    std::string mode = "tl2";        // tl2 | ostm | eager_opt | eager_pess | coarse | fine
    int threads = 8;
    int objects = 64;                // number of shared variables (fewer = more contention)
    int tx_size = 2;                 // distinct objects touched per transaction
    int read_pct = 20;               // percent of transactions that are read-only
    int ops_per_thread = 50000;      // committed transactions per thread
    int trial = 1;                   // also mixed into the RNG seed
};

struct Result {
    double elapsed_ms = 0.0;
    double kops_s = 0.0;     // committed transactions per millisecond = thousands per second
    double abort_pct = 0.0;  // aborted attempts / all attempts * 100 (always 0 for locks)
};

// xorshift64* PRNG: cheap, per-thread, deterministic for a given seed.
inline std::uint64_t next_rand(std::uint64_t& state) {
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545F4914F6CDD1DULL;
}

// Fill idxs with k distinct random indices in [0, n). Rejection sampling is
// fine here because k is small relative to n.
inline void pick_distinct(std::vector<int>& idxs, int k, int n, std::uint64_t& rng) {
    idxs.clear();
    while (static_cast<int>(idxs.size()) < k) {
        int cand = static_cast<int>(next_rand(rng) % static_cast<std::uint64_t>(n));
        if (std::find(idxs.begin(), idxs.end(), cand) == idxs.end()) {
            idxs.push_back(cand);
        }
    }
}

// Correctness check after every run: bank transfers must conserve the total;
// counter increments must add exactly tx_size per write transaction. Exits
// with status 1 if the final sum is wrong.
void verify_invariant(const Config& cfg, std::int64_t actual_sum, std::uint64_t total_writes) {
    const std::int64_t base_sum = static_cast<std::int64_t>(cfg.objects) * 1000;
    const std::int64_t expected_sum =
        (cfg.workload == "bank")
            ? base_sum
            : base_sum + static_cast<std::int64_t>(total_writes) * cfg.tx_size;

    if (actual_sum != expected_sum) {
        std::cerr << "INVARIANT FAILURE [" << cfg.mode << "/" << cfg.workload
                  << "]: expected=" << expected_sum << " actual=" << actual_sum << "\n";
        std::exit(1);
    }
}

// Run the workload with STM strategy S.
template <stm::Strategy S>
Result run_stm(const Config& cfg) {
    // stm::atomic is not copyable or movable, so the variables live behind pointers.
    std::vector<std::unique_ptr<stm::atomic<std::int64_t, S>>> vars;
    vars.reserve(cfg.objects);
    for (int i = 0; i < cfg.objects; ++i) {
        vars.push_back(std::make_unique<stm::atomic<std::int64_t, S>>(1000));
    }

    std::atomic<bool> start_flag{false};
    std::atomic<std::uint64_t> total_attempts{0};
    std::atomic<std::uint64_t> total_writes{0};
    // Read-only sums are accumulated here so the compiler can't optimize the
    // reads away.
    std::atomic<std::int64_t> sink{0};

    std::vector<std::thread> workers;
    workers.reserve(cfg.threads);

    for (int t = 0; t < cfg.threads; ++t) {
        workers.emplace_back([&, t]() {
            // Seed differs per thread and per trial, but the same configuration
            // sees the same sequence of transactions in every mode.
            std::uint64_t rng =
                0x9e3779b97f4a7c15ULL ^
                (static_cast<std::uint64_t>(t + 1) * 0xbf58476d1ce4e5b9ULL) ^
                (static_cast<std::uint64_t>(cfg.trial) * 0x94d049bb133111ebULL);
            std::vector<int> idxs;
            idxs.reserve(cfg.tx_size);
            std::uint64_t attempts = 0;
            std::uint64_t writes = 0;
            std::int64_t local_sink = 0;

            // Spin until every thread is created, so they all start together
            // and thread startup isn't timed.
            while (!start_flag.load(std::memory_order_acquire)) {}

            for (int op = 0; op < cfg.ops_per_thread; ++op) {
                // Choose the objects and the transaction type outside
                // atomic_run, so a retried attempt repeats the same transaction.
                pick_distinct(idxs, cfg.tx_size, cfg.objects, rng);
                const bool is_read = static_cast<int>(next_rand(rng) % 100) < cfg.read_pct;
                if (!is_read) ++writes;

                stm::atomic_run<S>([&]() {
                    // Counted inside the body, so every retry counts as an attempt.
                    ++attempts;
                    if (is_read) {
                        std::int64_t sum = 0;
                        for (int idx : idxs) sum += vars[idx]->load();
                        local_sink += sum;
                    } else if (cfg.workload == "bank") {
                        const int half = cfg.tx_size / 2;
                        for (int i = 0; i < half; ++i) {
                            vars[idxs[i]]->store(vars[idxs[i]]->load() - 1);
                        }
                        for (int i = half; i < 2 * half; ++i) {
                            vars[idxs[i]]->store(vars[idxs[i]]->load() + 1);
                        }
                    } else {  // counter
                        for (int idx : idxs) {
                            vars[idx]->store(vars[idx]->load() + 1);
                        }
                    }
                });
            }

            total_attempts.fetch_add(attempts, std::memory_order_relaxed);
            total_writes.fetch_add(writes, std::memory_order_relaxed);
            sink.fetch_add(local_sink, std::memory_order_relaxed);
        });
    }

    auto t0 = std::chrono::steady_clock::now();
    start_flag.store(true, std::memory_order_release);
    for (auto& w : workers) w.join();
    auto t1 = std::chrono::steady_clock::now();

    std::int64_t final_sum = 0;
    for (int i = 0; i < cfg.objects; ++i) {
        stm::atomic_run<S>([&]() { final_sum += vars[i]->load(); });
    }
    verify_invariant(cfg, final_sum, total_writes.load());

    // Every operation eventually commits once, so attempts - total_ops is the
    // number of aborted attempts.
    const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double total_ops = static_cast<double>(cfg.threads) * cfg.ops_per_thread;
    const double attempts = static_cast<double>(total_attempts.load());
    const double abort_pct = attempts > 0.0 ? ((attempts - total_ops) / attempts) * 100.0 : 0.0;

    return {elapsed_ms, total_ops / elapsed_ms, abort_pct};
}

// Lock-based baselines running the same workload with plain int64 values:
// coarse = one global mutex around every transaction; fine = one mutex per
// object, held for the whole transaction (two-phase locking).
Result run_locks(const Config& cfg, bool fine_grained) {
    std::vector<std::int64_t> vars(cfg.objects, 1000);
    std::mutex global_mtx;
    std::vector<std::mutex> fine_mtx(fine_grained ? cfg.objects : 1);

    std::atomic<bool> start_flag{false};
    std::atomic<std::uint64_t> total_writes{0};
    std::atomic<std::int64_t> sink{0};

    std::vector<std::thread> workers;
    workers.reserve(cfg.threads);

    for (int t = 0; t < cfg.threads; ++t) {
        workers.emplace_back([&, t]() {
            std::uint64_t rng =
                0x9e3779b97f4a7c15ULL ^
                (static_cast<std::uint64_t>(t + 1) * 0xbf58476d1ce4e5b9ULL) ^
                (static_cast<std::uint64_t>(cfg.trial) * 0x94d049bb133111ebULL);
            std::vector<int> idxs;
            idxs.reserve(cfg.tx_size);
            std::uint64_t writes = 0;
            std::int64_t local_sink = 0;

            while (!start_flag.load(std::memory_order_acquire)) {}

            for (int op = 0; op < cfg.ops_per_thread; ++op) {
                pick_distinct(idxs, cfg.tx_size, cfg.objects, rng);
                const bool is_read = static_cast<int>(next_rand(rng) % 100) < cfg.read_pct;
                if (!is_read) ++writes;

                if (fine_grained) {
                    // Always lock in ascending index order so two transactions
                    // can never wait on each other in a cycle (no deadlock).
                    std::sort(idxs.begin(), idxs.end());
                    for (int idx : idxs) fine_mtx[idx].lock();
                } else {
                    global_mtx.lock();
                }

                if (is_read) {
                    std::int64_t sum = 0;
                    for (int idx : idxs) sum += vars[idx];
                    local_sink += sum;
                } else if (cfg.workload == "bank") {
                    const int half = cfg.tx_size / 2;
                    for (int i = 0; i < half; ++i) vars[idxs[i]] -= 1;
                    for (int i = half; i < 2 * half; ++i) vars[idxs[i]] += 1;
                } else {
                    for (int idx : idxs) vars[idx] += 1;
                }

                if (fine_grained) {
                    for (auto it = idxs.rbegin(); it != idxs.rend(); ++it) fine_mtx[*it].unlock();
                } else {
                    global_mtx.unlock();
                }
            }

            total_writes.fetch_add(writes, std::memory_order_relaxed);
            sink.fetch_add(local_sink, std::memory_order_relaxed);
        });
    }

    auto t0 = std::chrono::steady_clock::now();
    start_flag.store(true, std::memory_order_release);
    for (auto& w : workers) w.join();
    auto t1 = std::chrono::steady_clock::now();

    std::int64_t final_sum = 0;
    for (std::int64_t v : vars) final_sum += v;
    verify_invariant(cfg, final_sum, total_writes.load());

    const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double total_ops = static_cast<double>(cfg.threads) * cfg.ops_per_thread;
    return {elapsed_ms, total_ops / elapsed_ms, 0.0};
}

// Parses "--key value" pairs (unknown keys are ignored), runs the requested
// mode, and prints one CSV row to stdout.
int main(int argc, char** argv) {
    Config cfg;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string key = argv[i];
        std::string val = argv[i + 1];
        if (key == "--sweep") cfg.sweep = val;
        else if (key == "--workload") cfg.workload = val;
        else if (key == "--mode") cfg.mode = val;
        else if (key == "--threads") cfg.threads = std::stoi(val);
        else if (key == "--objects") cfg.objects = std::stoi(val);
        else if (key == "--tx-size") cfg.tx_size = std::stoi(val);
        else if (key == "--read-pct") cfg.read_pct = std::stoi(val);
        else if (key == "--ops") cfg.ops_per_thread = std::stoi(val);
        else if (key == "--trial") cfg.trial = std::stoi(val);
    }

    Result res;
    if (cfg.mode == "tl2" || cfg.mode == "stm") res = run_stm<stm::Strategy::TL2>(cfg);
    else if (cfg.mode == "ostm") res = run_stm<stm::Strategy::OSTM>(cfg);
    else if (cfg.mode == "eager_opt") res = run_stm<stm::Strategy::EagerOpt>(cfg);
    else if (cfg.mode == "eager_pess") res = run_stm<stm::Strategy::EagerPess>(cfg);
    else if (cfg.mode == "coarse") res = run_locks(cfg, false);
    else if (cfg.mode == "fine") res = run_locks(cfg, true);
    else {
        std::cerr << "Unknown mode: " << cfg.mode << "\n";
        return 1;
    }

    std::cout << std::fixed << std::setprecision(2)
              << cfg.sweep << "," << cfg.workload << "," << cfg.mode << ","
              << cfg.threads << "," << cfg.objects << "," << cfg.tx_size << ","
              << cfg.read_pct << "," << cfg.trial << "," << res.elapsed_ms << ","
              << res.kops_s << "," << res.abort_pct << "\n";
    return 0;
}