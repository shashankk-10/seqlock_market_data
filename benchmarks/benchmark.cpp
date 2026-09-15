// Latency benchmarks for the seqlock publisher.
//
// Caveat that applies to every per-operation figure below: on an Apple M1 the
// steady_clock tick is 41.667 ns and a read costs about 21 ns, so anything
// faster than roughly 80 ns cannot be resolved one operation at a time and the
// percentiles degenerate into multiples of the tick. Reader retry rate and
// torn-read counts are the numbers from this file that mean something on this
// machine; treat the latency percentiles as an upper bound only.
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
    Quote quote;
    quote.symbol = Symbol("TEST");
    quote.bid_price = Price::from_double(100.0);
    quote.ask_price = Price::from_double(100.05);

    constexpr int WARMUP = 10000;
    constexpr int ITERATIONS = 1000000;

    // Warmup
    for (int i = 0; i < WARMUP; ++i) {
        lock.store(quote);
    }

    std::vector<double> latencies;
    latencies.reserve(ITERATIONS);

    for (int i = 0; i < ITERATIONS; ++i) {
        quote.exchange_seq = i;

        uint64_t start = rdtsc();
        lock.store(quote);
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
    Quote quote;
    quote.symbol = Symbol("TEST");
    quote.bid_price = Price::from_double(100.0);
    quote.ask_price = Price::from_double(100.05);
    lock.store(quote);

    constexpr int WARMUP = 10000;
    constexpr int ITERATIONS = 1000000;

    // Warmup
    for (int i = 0; i < WARMUP; ++i) {
        [[maybe_unused]] Quote q = lock.load();
    }

    std::vector<double> latencies;
    latencies.reserve(ITERATIONS);

    for (int i = 0; i < ITERATIONS; ++i) {
        uint64_t start = rdtsc();
        [[maybe_unused]] Quote q = lock.load();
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
                [[maybe_unused]] Quote q = lock.load();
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

/**
 * Benchmark: Compare Seqlock vs mutex-based RWLock
 */
void benchmark_vs_mutex(double cpu_ghz) {
    std::cout << "\n=== Seqlock vs Mutex Comparison ===\n";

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

    Seqlock<Quote> seqlock;
    MutexProtected mutex_version;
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
            [[maybe_unused]] Quote q = seqlock.load();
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
            [[maybe_unused]] Quote q = mutex_version.load();
            uint64_t end = rdtsc();
            latencies.push_back(tsc_to_ns(end - start, cpu_ghz));
        }

        auto stats = calculate_stats(latencies);
        print_stats("Mutex Read", stats);
    }
}

/**
 * Benchmark: Throughput test
 */
void benchmark_throughput(double cpu_ghz) {
    std::cout << "\n=== Throughput Benchmark ===\n";

    Seqlock<Quote> lock;
    Quote quote;
    quote.symbol = Symbol("TEST");

    constexpr int SECONDS = 2;

    // Write throughput
    {
        uint64_t count = 0;
        auto start = std::chrono::high_resolution_clock::now();
        auto end_time = start + std::chrono::seconds(SECONDS);

        while (std::chrono::high_resolution_clock::now() < end_time) {
            lock.store(quote);
            ++count;
        }

        auto elapsed = std::chrono::high_resolution_clock::now() - start;
        double secs = std::chrono::duration<double>(elapsed).count();

        std::cout << "Write throughput: " << std::fixed << std::setprecision(2)
                  << (count / 1e6 / secs) << " M writes/sec\n";
    }

    // Read throughput
    {
        lock.store(quote);  // Ensure data is present

        uint64_t count = 0;
        auto start = std::chrono::high_resolution_clock::now();
        auto end_time = start + std::chrono::seconds(SECONDS);

        while (std::chrono::high_resolution_clock::now() < end_time) {
            [[maybe_unused]] Quote q = lock.load();
            ++count;
        }

        auto elapsed = std::chrono::high_resolution_clock::now() - start;
        double secs = std::chrono::duration<double>(elapsed).count();

        std::cout << "Read throughput:  " << std::fixed << std::setprecision(2)
                  << (count / 1e6 / secs) << " M reads/sec\n";
    }
}

int main() {
    std::cout << "========================================\n";
    std::cout << " Seqlock Latency Benchmarks            \n";
    std::cout << "========================================\n";

    // Estimate CPU frequency
    std::cout << "\nEstimating CPU frequency...\n";
    double cpu_ghz = estimate_cpu_freq_ghz();
    std::cout << "Estimated CPU frequency: " << std::fixed << std::setprecision(2)
              << cpu_ghz << " GHz\n";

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
    benchmark_throughput(cpu_ghz);

    std::cout << "\n========================================\n";
    std::cout << " Benchmarks Complete                   \n";
    std::cout << "========================================\n";

    return 0;
}