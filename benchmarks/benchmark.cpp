// Latency benchmarks for the seqlock publisher.
//
// Caveat for every per-operation figure below: on Apple Silicon rdtsc() falls
// back to steady_clock, which ticks every 41.667 ns, and each clock call has a
// cost of its own (printed in the last section). A seqlock read or write is
// shorter than one tick, so the per-operation percentiles are multiples of the
// tick and each per-operation mean includes one clock call. The batch-timed
// section at the end, many operations between two clock reads, is the one that
// gives a cost per operation. The retry counts are exact.
//
// keep() stops the compiler from deleting the work being timed. Without it a
// seqlock that never leaves the function is optimised down to its fences, and
// a copy nobody reads is never made.
//
// Build:
//   g++ -std=c++17 -O3 -pthread -march=native -o benchmark benchmarks/benchmark.cpp

#include "../include/seqlock.hpp"
#include "../include/market_data_types.hpp"
#include "../include/market_data_publisher.hpp"

#include <iostream>
#include <iomanip>
#include <vector>
#include <algorithm>
#include <thread>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>

using namespace hft;

// Tells the compiler that value is read here and that any memory may change,
// so the store or copy that produced value has to really happen.
template <typename T>
inline void keep(T& value) {
    asm volatile("" : : "r"(&value) : "memory");
}

/**
 * CPU frequency estimation for RDTSC -> nanoseconds conversion
 */
double estimate_cpu_freq_ghz() {
    uint64_t start_tsc = rdtsc();
    auto start = std::chrono::high_resolution_clock::now();

    // Busy wait for 100ms
    while (std::chrono::high_resolution_clock::now() - start <
           std::chrono::milliseconds(100)) {
        // Busy wait
    }

    uint64_t end_tsc = rdtsc();
    auto end = std::chrono::high_resolution_clock::now();

    auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            end - start).count();
    uint64_t elapsed_tsc = end_tsc - start_tsc;

    return static_cast<double>(elapsed_tsc) / elapsed_ns;
}

/**
 * Convert TSC ticks to nanoseconds
 */
inline double tsc_to_ns(uint64_t ticks, double ghz) {
    return static_cast<double>(ticks) / ghz;
}

/**
 * Calculate percentiles from sorted latency data
 */
struct LatencyStats {
    double min_ns;
    double max_ns;
    double mean_ns;
    double p50_ns;
    double p90_ns;
    double p99_ns;
    double p999_ns;
    double stddev_ns;
};

LatencyStats calculate_stats(std::vector<double>& latencies) {
    if (latencies.empty()) {
        return {};
    }

    std::sort(latencies.begin(), latencies.end());

    LatencyStats stats;
    stats.min_ns = latencies.front();
    stats.max_ns = latencies.back();

    double sum = 0;
    for (double l : latencies) {
        sum += l;
    }
    stats.mean_ns = sum / latencies.size();

    auto percentile = [&](double p) {
        size_t idx = static_cast<size_t>(p * latencies.size());
        if (idx >= latencies.size()) idx = latencies.size() - 1;
        return latencies[idx];
    };

    stats.p50_ns = percentile(0.50);
    stats.p90_ns = percentile(0.90);
    stats.p99_ns = percentile(0.99);
    stats.p999_ns = percentile(0.999);

    // Standard deviation
    double sq_sum = 0;
    for (double l : latencies) {
        sq_sum += (l - stats.mean_ns) * (l - stats.mean_ns);
    }
    stats.stddev_ns = std::sqrt(sq_sum / latencies.size());

    return stats;
}

void print_stats(const std::string& name, const LatencyStats& stats) {
    std::cout << "\n" << name << ":\n";
    std::cout << std::fixed << std::setprecision(1);
    std::cout << "  Min:    " << std::setw(8) << stats.min_ns << " ns\n";
    std::cout << "  Mean:   " << std::setw(8) << stats.mean_ns << " ns\n";
    std::cout << "  p50:    " << std::setw(8) << stats.p50_ns << " ns\n";
    std::cout << "  p90:    " << std::setw(8) << stats.p90_ns << " ns\n";
    std::cout << "  p99:    " << std::setw(8) << stats.p99_ns << " ns\n";
    std::cout << "  p99.9:  " << std::setw(8) << stats.p999_ns << " ns\n";
    std::cout << "  Max:    " << std::setw(8) << stats.max_ns << " ns\n";
    std::cout << "  Stddev: " << std::setw(8) << stats.stddev_ns << " ns\n";
}

/**
 * Benchmark: Write latency (no contention)
 */
void benchmark_write_latency(double cpu_ghz) {
    std::cout << "\n=== Write Latency Benchmark ===\n";

    Seqlock<Quote> lock;
    keep(lock);
    Quote quote;
    quote.symbol = Symbol("TEST");
    quote.bid_price = Price::from_double(100.0);
    quote.ask_price = Price::from_double(100.05);

    constexpr int WARMUP = 10000;
    constexpr int ITERATIONS = 1000000;

    // Warmup
    for (int i = 0; i < WARMUP; ++i) {
        lock.store(quote);
        keep(lock);
    }

    std::vector<double> latencies;
    latencies.reserve(ITERATIONS);

    for (int i = 0; i < ITERATIONS; ++i) {
        quote.exchange_seq = i;

        uint64_t start = rdtsc();
        lock.store(quote);
        keep(lock);
        uint64_t end = rdtsc();

        latencies.push_back(tsc_to_ns(end - start, cpu_ghz));
    }

    auto stats = calculate_stats(latencies);
    print_stats("Write Latency (no contention)", stats);
}

/**
 * Benchmark: Read latency (no contention)
 */
void benchmark_read_latency_no_contention(double cpu_ghz) {
    std::cout << "\n=== Read Latency Benchmark (No Contention) ===\n";

    Seqlock<Quote> lock;
    keep(lock);
    Quote quote;
    quote.symbol = Symbol("TEST");
    quote.bid_price = Price::from_double(100.0);
    quote.ask_price = Price::from_double(100.05);
    lock.store(quote);

    constexpr int WARMUP = 10000;
    constexpr int ITERATIONS = 1000000;

    // Warmup
    for (int i = 0; i < WARMUP; ++i) {
        Quote q = lock.load();
        keep(q);
    }

    std::vector<double> latencies;
    latencies.reserve(ITERATIONS);

    for (int i = 0; i < ITERATIONS; ++i) {
        uint64_t start = rdtsc();
        Quote q = lock.load();
        keep(q);
        uint64_t end = rdtsc();

        latencies.push_back(tsc_to_ns(end - start, cpu_ghz));
    }

    auto stats = calculate_stats(latencies);
    print_stats("Read Latency (no contention)", stats);
}

/**
 * Benchmark: Read latency under write contention
 */
void benchmark_read_under_contention(double cpu_ghz) {
    std::cout << "\n=== Read Latency Under Write Contention ===\n";

    Seqlock<Quote> lock;
    std::atomic<bool> running{true};
    std::atomic<uint64_t> write_count{0};

    // Writer thread - continuous writes
    std::thread writer([&]() {
        Quote quote;
        quote.symbol = Symbol("TEST");
        uint64_t seq = 0;

        while (running) {
            quote.bid_price = Price(seq);
            quote.ask_price = Price(seq + 1);
            quote.exchange_seq = seq++;
            lock.store(quote);
            ++write_count;
        }
    });

    // Give writer time to start
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    constexpr int ITERATIONS = 1000000;
    std::vector<double> latencies;
    std::vector<int> retries;
    latencies.reserve(ITERATIONS);
    retries.reserve(ITERATIONS);

    for (int i = 0; i < ITERATIONS; ++i) {
        int retry_count = 0;
        Quote result;

        uint64_t start = rdtsc();

        // This manually implements the retry loop to count retries
        std::size_t seq0, seq1;
        do {
            seq0 = lock.sequence();
            if (seq0 & 1) {
                ++retry_count;
                continue;
            }
            result = lock.load();
            keep(result);
            seq1 = lock.sequence();
            if (seq0 != seq1) {
                ++retry_count;
            }
        } while (seq0 != seq1 || (seq0 & 1));

        uint64_t end = rdtsc();

        latencies.push_back(tsc_to_ns(end - start, cpu_ghz));
        retries.push_back(retry_count);
    }

    running = false;
    writer.join();

    auto stats = calculate_stats(latencies);
    print_stats("Read Latency (under contention)", stats);

    // Retry statistics
    uint64_t total_retries = 0;
    int max_retry = 0;
    int reads_with_retry = 0;
    for (int r : retries) {
        total_retries += r;
        if (r > max_retry) max_retry = r;
        if (r > 0) ++reads_with_retry;
    }

    std::cout << "\nRetry Statistics:\n";
    std::cout << "  Total retries: " << total_retries << "\n";
    std::cout << "  Max retries:   " << max_retry << "\n";
    std::cout << "  Reads with retry: " << reads_with_retry
              << " (" << 100.0 * reads_with_retry / ITERATIONS << "%)\n";
    std::cout << "  Writer updates: " << write_count << "\n";
}

/**
 * Benchmark: Multiple readers, single writer
 */
void benchmark_multi_reader(double cpu_ghz, int num_readers) {
    std::cout << "\n=== Multi-Reader Benchmark (" << num_readers << " readers) ===\n";

    Seqlock<Quote> lock;
    std::atomic<bool> start{false};
    std::atomic<bool> stop{false};
    std::atomic<int> ready{0};

    std::vector<std::vector<double>> all_latencies(num_readers);
    std::vector<uint64_t> retry_counts(num_readers, 0);

    // Writer thread
    std::thread writer([&]() {
        Quote quote;
        quote.symbol = Symbol("TEST");
        uint64_t seq = 0;

        // Wait for readers
        while (ready < num_readers) {
            std::this_thread::yield();
        }
        start = true;

        while (!stop) {
            quote.exchange_seq = seq++;
            lock.store(quote);

            // Simulate realistic write rate (~10,000/sec)
            for (int i = 0; i < 1000; ++i) {
                __asm__ volatile("yield" ::: "memory");
            }
        }
    });

    // Reader threads
    std::vector<std::thread> readers;
    for (int r = 0; r < num_readers; ++r) {
        readers.emplace_back([&, r]() {
            constexpr int ITERATIONS = 100000;
            all_latencies[r].reserve(ITERATIONS);

            ++ready;
            while (!start) {
                std::this_thread::yield();
            }

            for (int i = 0; i < ITERATIONS; ++i) {
                uint64_t start_tsc = rdtsc();
                Quote q = lock.load();
                keep(q);
                uint64_t end_tsc = rdtsc();

                all_latencies[r].push_back(tsc_to_ns(end_tsc - start_tsc, cpu_ghz));
            }
        });
    }

    for (auto& t : readers) {
        t.join();
    }
    stop = true;
    writer.join();

    // Aggregate statistics
    std::vector<double> combined;
    for (const auto& v : all_latencies) {
        combined.insert(combined.end(), v.begin(), v.end());
    }

    auto stats = calculate_stats(combined);
    print_stats("Aggregated Read Latency", stats);
}

// Simple mutex-based implementation for comparison
struct MutexProtected {
    mutable std::mutex mutex;
    Quote data;

    void store(const Quote& q) {
        std::lock_guard<std::mutex> lock(mutex);
        data = q;
    }

    Quote load() const {
        std::lock_guard<std::mutex> lock(mutex);
        return data;
    }
};

/**
 * Benchmark: Compare Seqlock vs mutex-based RWLock
 */
void benchmark_vs_mutex(double cpu_ghz) {
    std::cout << "\n=== Seqlock vs Mutex Comparison ===\n";

    Seqlock<Quote> seqlock;
    MutexProtected mutex_version;
    keep(seqlock);
    keep(mutex_version);
    Quote quote;
    quote.symbol = Symbol("TEST");

    constexpr int ITERATIONS = 100000;

    // Benchmark seqlock writes
    {
        std::vector<double> latencies;
        latencies.reserve(ITERATIONS);

        for (int i = 0; i < ITERATIONS; ++i) {
            uint64_t start = rdtsc();
            seqlock.store(quote);
            keep(seqlock);
            uint64_t end = rdtsc();
            latencies.push_back(tsc_to_ns(end - start, cpu_ghz));
        }

        auto stats = calculate_stats(latencies);
        print_stats("Seqlock Write", stats);
    }

    // Benchmark mutex writes
    {
        std::vector<double> latencies;
        latencies.reserve(ITERATIONS);

        for (int i = 0; i < ITERATIONS; ++i) {
            uint64_t start = rdtsc();
            mutex_version.store(quote);
            keep(mutex_version);
            uint64_t end = rdtsc();
            latencies.push_back(tsc_to_ns(end - start, cpu_ghz));
        }

        auto stats = calculate_stats(latencies);
        print_stats("Mutex Write", stats);
    }

    // Benchmark seqlock reads
    {
        std::vector<double> latencies;
        latencies.reserve(ITERATIONS);

        for (int i = 0; i < ITERATIONS; ++i) {
            uint64_t start = rdtsc();
            Quote q = seqlock.load();
            keep(q);
            uint64_t end = rdtsc();
            latencies.push_back(tsc_to_ns(end - start, cpu_ghz));
        }

        auto stats = calculate_stats(latencies);
        print_stats("Seqlock Read", stats);
    }

    // Benchmark mutex reads
    {
        std::vector<double> latencies;
        latencies.reserve(ITERATIONS);

        for (int i = 0; i < ITERATIONS; ++i) {
            uint64_t start = rdtsc();
            Quote q = mutex_version.load();
            keep(q);
            uint64_t end = rdtsc();
            latencies.push_back(tsc_to_ns(end - start, cpu_ghz));
        }

        auto stats = calculate_stats(latencies);
        print_stats("Mutex Read", stats);
    }
}

// Nanoseconds from start to now.
double ns_since(std::chrono::steady_clock::time_point start) {
    auto elapsed = std::chrono::steady_clock::now() - start;
    return static_cast<double>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
}

/**
 * Benchmark: cost per operation, batch-timed
 *
 * OPS operations between two clock reads, best of RUNS. This is the only way
 * here to time something shorter than the clock's tick. Single thread, so
 * the seqlock read never retries and the mutex is never contended.
 */
void benchmark_batch_cost() {
    std::cout << "\n=== Cost Per Operation (batch-timed, single thread, best of 5) ===\n";

    constexpr int OPS = 10000000;
    constexpr int RUNS = 5;

    Seqlock<Quote> lock;
    MutexProtected mutex_version;
    keep(lock);
    keep(mutex_version);
    Quote quote;
    quote.symbol = Symbol("TEST");
    lock.store(quote);
    mutex_version.store(quote);

    double clock_ns = 1e30;
    double seqlock_write_ns = 1e30;
    double seqlock_read_ns = 1e30;
    double mutex_write_ns = 1e30;
    double mutex_read_ns = 1e30;

    for (int run = 0; run < RUNS; ++run) {
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < OPS; ++i) {
            uint64_t t = rdtsc();
            keep(t);
        }
        clock_ns = std::min(clock_ns, ns_since(start) / OPS);

        start = std::chrono::steady_clock::now();
        for (int i = 0; i < OPS; ++i) {
            quote.exchange_seq = static_cast<uint64_t>(i);
            lock.store(quote);
            keep(lock);
        }
        seqlock_write_ns = std::min(seqlock_write_ns, ns_since(start) / OPS);

        start = std::chrono::steady_clock::now();
        for (int i = 0; i < OPS; ++i) {
            Quote q = lock.load();
            keep(q);
        }
        seqlock_read_ns = std::min(seqlock_read_ns, ns_since(start) / OPS);

        start = std::chrono::steady_clock::now();
        for (int i = 0; i < OPS; ++i) {
            quote.exchange_seq = static_cast<uint64_t>(i);
            mutex_version.store(quote);
            keep(mutex_version);
        }
        mutex_write_ns = std::min(mutex_write_ns, ns_since(start) / OPS);

        start = std::chrono::steady_clock::now();
        for (int i = 0; i < OPS; ++i) {
            Quote q = mutex_version.load();
            keep(q);
        }
        mutex_read_ns = std::min(mutex_read_ns, ns_since(start) / OPS);
    }

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "  rdtsc() call:  " << std::setw(6) << clock_ns << " ns\n";
    std::cout << "  Seqlock write: " << std::setw(6) << seqlock_write_ns << " ns\n";
    std::cout << "  Seqlock read:  " << std::setw(6) << seqlock_read_ns << " ns\n";
    std::cout << "  Mutex write:   " << std::setw(6) << mutex_write_ns << " ns\n";
    std::cout << "  Mutex read:    " << std::setw(6) << mutex_read_ns << " ns\n";
}

int main() {
    std::cout << "========================================\n";
    std::cout << " Seqlock Latency Benchmarks            \n";
    std::cout << "========================================\n";

    // Timer ticks per ns: the TSC rate on x86. Elsewhere rdtsc() falls back
    // to steady_clock, which counts in ns, so this prints about 1.00.
    std::cout << "\nEstimating timer rate...\n";
    double cpu_ghz = estimate_cpu_freq_ghz();
    std::cout << "Timer ticks per ns: " << std::fixed << std::setprecision(2)
              << cpu_ghz << "\n";

    std::cout << "\nStructure sizes:\n";
    std::cout << "  Quote: " << sizeof(Quote) << " bytes\n";
    std::cout << "  Seqlock<Quote>: " << sizeof(Seqlock<Quote>) << " bytes\n";

    // Run benchmarks
    benchmark_write_latency(cpu_ghz);
    benchmark_read_latency_no_contention(cpu_ghz);
    benchmark_read_under_contention(cpu_ghz);
    benchmark_multi_reader(cpu_ghz, 4);
    benchmark_multi_reader(cpu_ghz, 8);
    benchmark_vs_mutex(cpu_ghz);
    benchmark_batch_cost();

    std::cout << "\n========================================\n";
    std::cout << " Benchmarks Complete                   \n";
    std::cout << "========================================\n";

    return 0;
}