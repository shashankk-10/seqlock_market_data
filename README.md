# seqlock_market_data

A single-writer, many-reader seqlock in C++17 (header-only), and a small
market-data publisher built on it: one seqlock per symbol for quotes, trades and
depth. The writer never waits for a reader.

- The writer makes the sequence counter odd, writes the data, then makes it even.
- A reader copies the data and keeps the copy only if the counter was even and
  did not move. Otherwise it tries again.

## Files

| File | What it holds |
|---|---|
| `include/seqlock.hpp` | `Seqlock<T>`: `store`, `load` (retries), `try_load` (one attempt), `sequence` |
| `include/market_data_types.hpp` | `Quote` (64 B), `Trade`, `MarketDepth`, fixed-point `Price` and `Quantity` |
| `include/market_data_publisher.hpp` | `MarketDataPublisher`: fixed slots, one seqlock per symbol and type |
| `src/main.cpp` | Demo: a feed thread per symbol, two reader threads per symbol, 5 s |
| `benchmarks/benchmark.cpp` | Write and read cost, readers under a busy writer, seqlock vs mutex |
| `tests/tests_seqlock.cpp` | Single-thread checks and the torn-read test |

## Build, test, run

    cmake -S . -B build && cmake --build build -j
    ctest --test-dir build --output-on-failure
    ./build/benchmark
    ./build/market_data_demo

The default build is Release (-O3). The tests do not use `assert()`, so they
also check in Release.

## What the test checks

One writer thread stores 5 million quotes as fast as it can while 3 reader
threads load them. Every field of a test quote is derived from one number, so a
copy that mixes two writes is easy to spot.

- No copy returned by `load()` or accepted by `try_load()` may be torn.
- Each reader must see the quotes in order.
- Control: the test also counts torn copies among those `try_load()` rejected.
  They show that the checker does see tearing when it happens.

Result on the machine below: 0 torn and 0 out of order in 7.6 M loads; 17,659
rejected copies were torn (`results/tests.txt`). With the sequence re-check
removed from `load()`, the same test fails with 950 torn copies.

## Results

Machine: Apple M1 (MacBookAir10,1, 4 P-cores + 4 E-cores, 8 GB), macOS 15.6,
Apple clang 17.0.0, Release build. Raw output of three runs:
`results/benchmark.txt`.

Cost per operation, one thread, batch-timed (10 M operations between two clock
reads, best of 5), range over three runs:

| Operation | ns |
|---|---|
| Seqlock read (`load`, 64 B quote) | 2.78 to 2.83 |
| Seqlock write (`store`) | 8.17 to 8.26 |
| Mutex read | 9.82 to 10.06 |
| Mutex write | 9.86 to 10.04 |
| One clock call (`rdtsc()`, here `steady_clock`) | 17.0 to 17.4 |

With a writer storing as fast as it can on another thread, 93.6% to 96.9% of
reads had to retry at least once, and the worst single read retried 365 to
25,593 times. A seqlock reader can starve under a busy writer.

## Limits of the timer

- On Apple Silicon `rdtsc()` falls back to `std::chrono::steady_clock`. It
  ticks every 41.67 ns and one call costs about 17 ns.
- A read costs less than one tick, so the per-operation percentiles the
  benchmark prints are multiples of the tick, and each per-operation mean
  includes one clock call. Only the batch-timed figures above are a cost per
  operation.
- macOS cannot pin a thread to a core, so the threaded numbers depend on where
  the scheduler puts each thread.
