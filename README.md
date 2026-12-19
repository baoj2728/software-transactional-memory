# Software Transactional Memory in C++

A C++17 software transactional memory (STM) library with four interchangeable concurrency-control protocols, plus a correctness suite and a benchmark harness that compares them against lock-based synchronization.

```cpp
#include "stm/stm.hpp"

constexpr auto S = stm::Strategy::TL2;   // or OSTM, EagerOpt, EagerPess

stm::atomic<long, S> from{100}, to{0};

stm::atomic_run<S>([&] {                 // all-or-nothing; retried on conflict
    from.store(from.load() - 10);
    to += 10;
});
```

## Protocols

| Strategy | Versioning | Reads | Writes |
|---|---|---|---|
| `TL2` | Lazy (write buffer) | Optimistic | Optimistic, locked at commit |
| `OSTM` | Lazy (write buffer) | Optimistic | Pessimistic, locked on first write |
| `EagerOpt` | Eager (in place + undo log) | Optimistic | Pessimistic, locked on first write |
| `EagerPess` | Eager (in place + undo log) | Pessimistic (reader lock) | Pessimistic (writer lock) |

The strategy is a template parameter, so each protocol compiles to its own code path with no run-time dispatch. Conflicts are tracked per `stm::atomic` object; a transaction that loses a conflict aborts immediately and retries with randomized exponential backoff, so threads never block on each other. TL2 and OSTM follow Dice, Shalev & Shavit (2006) and Harris & Fraser (2003).

## Build and test

Requires CMake 3.16+ and a C++20 compiler (the sources are C++17; the build uses `-std=c++20`).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/correctness_tests
```

The tests check atomicity, isolation, and rollback for all four protocols, including multi-threaded conservation and snapshot-consistency stress tests. They also pass under ThreadSanitizer (`-DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1"`).

## Benchmarks

`benchmarks` runs one configuration and prints a CSV row of throughput and abort rate:

```bash
./build/benchmarks --workload bank --mode tl2 --threads 8 --objects 256 \
                   --tx-size 2 --read-pct 20 --ops 50000
```

Modes are the four STM protocols plus `coarse` (one global mutex) and `fine` (per-object mutexes). Workloads are `bank` (transfers that conserve a total) and `counter` (increments).

![Throughput across contention, read ratio, transaction size, and thread count](docs/figures/fig4_throughput.png)

On an 8-core Intel i7-9700 (29 configurations, 5 trials each; raw data in [`report_data_ghc/`](report_data_ghc/)):

- **TL2** is the most consistent: best geometric-mean throughput, and the lowest abort rates under high contention because it holds locks only during commit.
- **EagerPess** is fastest at low contention, since it avoids the shared version clock that limits how far the other three protocols scale.
- **Optimistic reads** win read-heavy workloads, because reading never writes to shared lock metadata.
- **Fine-grained locking** remains competitive when conflicts are rare, and a global lock wins single-threaded runs and very large transactions.

## Layout

```
include/stm/     public API (stm.hpp, atomic.hpp) and transaction context
src/             commit, abort, and validation for each protocol
tests/           correctness and stress tests
benchmarks/      benchmark driver
analysis/        plotting script and charts
```
