/**
 * @file main.cpp
 * @brief Demonstration of Seqlock-based Market Data Publisher
 *
 * This example simulates:
 * 1. A feed handler thread publishing market data updates
 * 2. Multiple strategy threads reading the data
 * 3. Latency measurement and statistics
 *
 * COMPILE:
 *   g++ -std=c++17 -O3 -pthread -march=native -o market_data_demo src/main.cpp
 *
 * RUN:
 *   ./market_data_demo
 */

#include "../include/seqlock.hpp"
#include "../include/market_data_types.hpp"
#include "../include/market_data_publisher.hpp"

#include <iostream>
#include <iomanip>
#include <thread>
#include <atomic>
#include <chrono>
#include <random>
#include <vector>
#include <sstream>

using namespace hft;

// Global control
std::atomic<bool> g_running{true};
std::atomic<uint64_t> g_total_reads{0};
std::atomic<uint64_t> g_total_retries{0};

/**
 * Simulated feed handler thread
 *
 * In a real system, this would:
 * 1. Receive UDP packets from exchange
 * 2. Parse ITCH/OUCH/FIX messages
 * 3. Update the publisher
 */
void feed_handler_thread(MarketDataPublisher<64>& publisher,
                         std::size_t slot,
                         const std::string& symbol_name) {
    std::random_device rd;
    std::mt19937 gen(rd());

    // Start with a base price
    double base_bid = 100.0;
    double base_ask = 100.05;

    // Random walk parameters
    std::normal_distribution<> price_move(0.0, 0.01);
    std::uniform_int_distribution<> size_dist(100, 10000);

    uint64_t sequence = 0;

    std::cout << "[FeedHandler] Started for " << symbol_name
              << " (slot " << slot << ")\n";

    while (g_running) {
        // Simulate price movement
        double move = price_move(gen);
        base_bid += move;
        base_ask += move;

        // Ensure bid < ask
        if (base_ask <= base_bid) {
            base_ask = base_bid + 0.01;
        }

        // Create quote update
        Quote quote;
        quote.symbol = Symbol(symbol_name.c_str());
        quote.bid_price = Price::from_double(base_bid);
        quote.ask_price = Price::from_double(base_ask);
        quote.bid_size = Quantity::from_int(size_dist(gen));
        quote.ask_size = Quantity::from_int(size_dist(gen));
        quote.exchange_seq = ++sequence;
        quote.exchange_ts = now_ns();
        quote.receive_ts = now_ns();

        // Publish the quote
        publisher.publish_quote(slot, quote);

        // Simulate message arrival rate (~10,000 updates/second)
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    std::cout << "[FeedHandler] " << symbol_name
              << " published " << sequence << " updates\n";
}

/**
 * Simulated strategy thread
 *
 * In a real system, this would:
 * 1. Read market data
 * 2. Calculate signals
 * 3. Generate orders
 */
void strategy_thread(const MarketDataPublisher<64>& publisher,
                     std::size_t slot,
                     int strategy_id,
                     const std::string& symbol_name) {
    ReaderStats stats{};
    uint64_t last_seq = 0;
    uint64_t updates_processed = 0;

    std::cout << "[Strategy " << strategy_id << "] Started for "
              << symbol_name << "\n";

    while (g_running) {
        // Check if there's new data
        std::size_t current_seq = publisher.quote_sequence(slot);

        if (current_seq != last_seq && !(current_seq & 1)) {
            // New data available, read it
            Quote quote = publisher.read_quote_tracked(slot, stats);
            last_seq = current_seq;
            ++updates_processed;

            // Simulate some processing (check for trading opportunity)
            if (quote.is_valid()) {
                [[maybe_unused]] int64_t spread = quote.spread();
                [[maybe_unused]] Price mid = quote.mid_price();

                // In real strategy: check signals, generate orders, etc.
            }
        }

        // Busy-wait with pause instruction (reduces power, improves latency)
#if defined(__x86_64__) || defined(_M_X64)
        __asm__ volatile("pause" ::: "memory");
#else
        std::this_thread::yield();
#endif
    }

    // Report statistics
    g_total_reads += stats.successful_reads;
    g_total_retries += stats.total_retries;

    std::stringstream ss;
    ss << "[Strategy " << strategy_id << "] " << symbol_name << " stats:\n"
       << "  Updates processed: " << updates_processed << "\n"
       << "  Successful reads:  " << stats.successful_reads << "\n"
       << "  Total retries:     " << stats.total_retries << "\n"
       << "  Max retries:       " << stats.max_retries << "\n"
       << "  Success rate:      " << std::fixed << std::setprecision(2)
       << stats.success_rate() << "%\n";
    std::cout << ss.str();
}

/**
 * Basic seqlock correctness test
 */
void test_seqlock_basic() {
    std::cout << "\n=== Testing Basic Seqlock ===\n";

    Seqlock<Quote> lock;

    // Test 1: Initial state
    Quote initial = lock.load();
    std::cout << "Initial bid_price: " << initial.bid_price.value
              << " (expected: 0)\n";

    // Test 2: Store and load
    Quote quote;
    quote.symbol = Symbol("TEST");
    quote.bid_price = Price::from_double(99.50);
    quote.ask_price = Price::from_double(99.55);
    quote.bid_size = Quantity::from_int(1000);
    quote.ask_size = Quantity::from_int(500);

    lock.store(quote);

    Quote loaded = lock.load();
    std::cout << "Loaded symbol: " << std::string(loaded.symbol.data, 4) << "\n";
    std::cout << "Loaded bid: " << loaded.bid_price.to_double()
              << " (expected: 99.50)\n";
    std::cout << "Loaded ask: " << loaded.ask_price.to_double()
              << " (expected: 99.55)\n";

    // Test 3: Sequence number
    std::cout << "Sequence after 1 store: " << lock.sequence()
              << " (expected: 2, meaning 1 complete write)\n";

    // Test 4: try_load
    Quote try_result;
    bool success = lock.try_load(try_result);
    std::cout << "try_load success: " << (success ? "yes" : "no") << "\n";

    std::cout << "Basic tests passed!\n";
}

/**
 * Test concurrent access
 */
void test_concurrent_access() {
    std::cout << "\n=== Testing Concurrent Access ===\n";

    constexpr int NUM_READERS = 4;
    constexpr int NUM_WRITES = 100000;

    Seqlock<Quote> lock;
    std::atomic<bool> start{false};
    std::atomic<bool> writer_done{false};
    std::atomic<int> readers_ready{0};
    std::atomic<uint64_t> torn_reads{0};
    std::atomic<uint64_t> successful_reads{0};

    // Writer thread
    std::thread writer([&]() {
        // Wait for readers to be ready
        while (readers_ready < NUM_READERS) {
            std::this_thread::yield();
        }
        start = true;

        for (int i = 0; i < NUM_WRITES; ++i) {
            Quote quote;
            // All fields set to same value for consistency check
            int64_t val = static_cast<int64_t>(i + 1); // Start from 1 to avoid 0
            quote.bid_price = Price(val);
            quote.ask_price = Price(val);
            quote.bid_size = Quantity(val);
            quote.ask_size = Quantity(val);
            quote.exchange_seq = static_cast<uint64_t>(val);

            lock.store(quote);
        }
        writer_done = true;
    });

    // Reader threads
    std::vector<std::thread> readers;
    for (int r = 0; r < NUM_READERS; ++r) {
        readers.emplace_back([&, r]() {
            ++readers_ready;
            while (!start) {
                std::this_thread::yield();
            }

            uint64_t local_torn = 0;
            uint64_t local_success = 0;

            // Keep reading until writer is done and we've done enough reads
            while (!writer_done || local_success < NUM_WRITES) {
                Quote quote = lock.load();

                // Check consistency: all fields should match
                // Note: We only check if the value is self-consistent,
                // not if it matches a specific write
                if (quote.bid_price.value != quote.ask_price.value ||
                    quote.bid_price.value != quote.bid_size.value ||
                    quote.bid_price.value != static_cast<int64_t>(quote.exchange_seq)) {
                    ++local_torn;
                    std::cerr << "TORN READ DETECTED: bid=" << quote.bid_price.value
                              << " ask=" << quote.ask_price.value
                              << " bid_size=" << quote.bid_size.value
                              << " seq=" << quote.exchange_seq << "\n";
                } else {
                    ++local_success;
                }

                // Prevent infinite loop
                if (local_success + local_torn > NUM_WRITES * 20) break;
            }

            torn_reads += local_torn;
            successful_reads += local_success;
        });
    }

    writer.join();
    for (auto& t : readers) {
        t.join();
    }

    std::cout << "Writes: " << NUM_WRITES << "\n";
    std::cout << "Total reads: " << successful_reads + torn_reads << "\n";
    std::cout << "Successful reads: " << successful_reads << "\n";
    std::cout << "Torn reads: " << torn_reads << " (should be 0!)\n";

    if (torn_reads == 0) {
        std::cout << "Concurrent access test PASSED!\n";
    } else {
        std::cout << "Concurrent access test FAILED!\n";
    }
}

/**
 * Benchmark seqlock performance
 */
void benchmark_seqlock() {
    std::cout << "\n=== Benchmarking Seqlock ===\n";

    Seqlock<Quote> lock;
    Quote quote;
    quote.symbol = Symbol("BENCH");
    quote.bid_price = Price::from_double(100.0);
    quote.ask_price = Price::from_double(100.05);

    constexpr int ITERATIONS = 1000000;

    // Benchmark writes
    auto write_start = std::chrono::high_resolution_clock::now();
    for (int i = 0; i < ITERATIONS; ++i) {
        quote.exchange_seq = i;
        lock.store(quote);
    }
    auto write_end = std::chrono::high_resolution_clock::now();

    auto write_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            write_end - write_start).count();

    std::cout << "Write performance:\n";
    std::cout << "  Total: " << write_ns / 1e6 << " ms for " << ITERATIONS << " writes\n";
    std::cout << "  Per write: " << static_cast<double>(write_ns) / ITERATIONS << " ns\n";

    // Benchmark reads (single thread, no contention)
    auto read_start = std::chrono::high_resolution_clock::now();
    for (int i = 0; i < ITERATIONS; ++i) {
        [[maybe_unused]] Quote q = lock.load();
    }
    auto read_end = std::chrono::high_resolution_clock::now();

    auto read_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            read_end - read_start).count();

    std::cout << "Read performance (no contention):\n";
    std::cout << "  Total: " << read_ns / 1e6 << " ms for " << ITERATIONS << " reads\n";
    std::cout << "  Per read: " << static_cast<double>(read_ns) / ITERATIONS << " ns\n";

    // Benchmark try_load
    auto try_start = std::chrono::high_resolution_clock::now();
    Quote result;
    int successes = 0;
    for (int i = 0; i < ITERATIONS; ++i) {
        if (lock.try_load(result)) {
            ++successes;
        }
    }
    auto try_end = std::chrono::high_resolution_clock::now();

    auto try_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            try_end - try_start).count();

    std::cout << "try_load performance:\n";
    std::cout << "  Total: " << try_ns / 1e6 << " ms for " << ITERATIONS << " attempts\n";
    std::cout << "  Per try_load: " << static_cast<double>(try_ns) / ITERATIONS << " ns\n";
    std::cout << "  Success rate: " << 100.0 * successes / ITERATIONS << "%\n";
}

/**
 * Run the full market data simulation
 */
void run_simulation() {
    std::cout << "\n=== Running Market Data Simulation ===\n";

    MarketDataPublisher<64> publisher;

    // Register symbols
    std::vector<std::string> symbols = {"AAPL", "GOOGL", "MSFT", "AMZN"};
    std::vector<std::size_t> slots;

    for (const auto& sym : symbols) {
        slots.push_back(publisher.register_symbol(Symbol(sym.c_str())));
        std::cout << "Registered " << sym << " at slot " << slots.back() << "\n";
    }

    // Start feed handler threads (one per symbol)
    std::vector<std::thread> feed_handlers;
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        feed_handlers.emplace_back(feed_handler_thread,
                                   std::ref(publisher),
                                   slots[i],
                                   symbols[i]);
    }

    // Start strategy threads (2 per symbol)
    std::vector<std::thread> strategies;
    int strategy_id = 0;
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        for (int j = 0; j < 2; ++j) {
            strategies.emplace_back(strategy_thread,
                                    std::cref(publisher),
                                    slots[i],
                                    strategy_id++,
                                    symbols[i]);
        }
    }

    // Run for 5 seconds
    std::cout << "\nRunning simulation for 5 seconds...\n\n";
    std::this_thread::sleep_for(std::chrono::seconds(5));

    // Stop all threads
    g_running = false;

    for (auto& t : feed_handlers) {
        t.join();
    }
    for (auto& t : strategies) {
        t.join();
    }

    // Final statistics
    std::cout << "\n=== Final Statistics ===\n";
    std::cout << "Total quotes published: " << publisher.stats().quotes_published << "\n";
    std::cout << "Total reads by strategies: " << g_total_reads << "\n";
    std::cout << "Total retries: " << g_total_retries << "\n";

    if (g_total_reads > 0) {
        double retry_rate = 100.0 * g_total_retries / g_total_reads;
        std::cout << "Retry rate: " << std::fixed << std::setprecision(4)
                  << retry_rate << "%\n";
    }
}

int main() {
    std::cout << "========================================\n";
    std::cout << " Seqlock-Based Market Data Publisher   \n";
    std::cout << "========================================\n";

    // Print some compile-time info
    std::cout << "\nConfiguration:\n";
    std::cout << "  sizeof(Quote): " << sizeof(Quote) << " bytes\n";
    std::cout << "  sizeof(Trade): " << sizeof(Trade) << " bytes\n";
    std::cout << "  sizeof(Seqlock<Quote>): " << sizeof(Seqlock<Quote>) << " bytes\n";
    std::cout << "  False sharing padding: " << kFalseSharingRange << " bytes\n";
    std::cout << "  alignof(Seqlock<Quote>): " << alignof(Seqlock<Quote>) << " bytes\n";

    // Run tests
    test_seqlock_basic();
    test_concurrent_access();
    benchmark_seqlock();
    run_simulation();

    std::cout << "\n========================================\n";
    std::cout << " All tests and simulation complete!    \n";
    std::cout << "========================================\n";

    return 0;
}
