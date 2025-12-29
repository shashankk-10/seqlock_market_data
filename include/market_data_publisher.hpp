/**
 * @file market_data_publisher.hpp
 * @brief Seqlock-based market data distribution system
 *
 * ARCHITECTURE:
 *
 *   Feed Handler Thread              Strategy Threads (N)
 *         |                          /    |    \
 *         v                         v     v     v
 *   +-------------+           +--------+ +--------+ +--------+
 *   | Publisher   |---------->| Reader | | Reader | | Reader |
 *   | (writes)    |  Seqlock  | (reads)| | (reads)| | (reads)|
 *   +-------------+           +--------+ +--------+ +--------+
 *
 * KEY PROPERTIES:
 * 1. Publisher (feed handler) never blocks
 * 2. Readers (strategies) get consistent snapshots
 * 3. No memory allocation on the hot path
 * 4. Zero-copy for readers (just memcpy of data)
 */

#pragma once

#include "seqlock.hpp"
#include "market_data_types.hpp"
#include <array>
#include <memory>
#include <unordered_map>
#include <string>
#include <vector>
#include <optional>
#include <functional>
#include <stdexcept>

namespace hft {

/**
 * Statistics for monitoring publisher performance
 */
    struct PublisherStats {
        uint64_t quotes_published;
        uint64_t trades_published;
        uint64_t depth_updates;
        uint64_t publish_latency_sum_ns;
        uint64_t publish_count;

        [[nodiscard]] double avg_publish_latency_ns() const {
            return publish_count > 0
                   ? static_cast<double>(publish_latency_sum_ns) / publish_count
                   : 0.0;
        }
    };

/**
 * Statistics for monitoring reader performance
 */
    struct ReaderStats {
        uint64_t successful_reads;
        uint64_t failed_reads;      // Reads that required retry
        uint64_t total_retries;     // Total retry count
        uint64_t max_retries;       // Max retries for single read
        uint64_t read_latency_sum_ns;

        [[nodiscard]] double success_rate() const {
            uint64_t total = successful_reads + failed_reads;
            return total > 0
                   ? static_cast<double>(successful_reads) / total * 100.0
                   : 0.0;
        }

        [[nodiscard]] double avg_read_latency_ns() const {
            return successful_reads > 0
                   ? static_cast<double>(read_latency_sum_ns) / successful_reads
                   : 0.0;
        }
    };

/**
 * @brief Multi-symbol market data publisher using seqlocks
 *
 * DESIGN DECISIONS:
 *
 * 1. FIXED SYMBOL SLOTS:
 *    - Pre-allocate N seqlocks for N symbols at startup
 *    - No dynamic allocation on hot path
 *    - Symbol -> slot mapping via hash map (setup phase only)
 *
 * 2. SEPARATE SEQLOCKS PER SYMBOL:
 *    - Different symbols can be updated concurrently (by different feeds)
 *    - Readers of AAPL don't contend with readers of GOOGL
 *    - Better cache utilization
 *
 * 3. COMBINED STRUCTURE:
 *    - Quote, Trade, and MarketDepth can share a seqlock
 *    - Or use separate seqlocks for different update frequencies
 *
 * @tparam MaxSymbols Maximum number of symbols supported
 */
    template <std::size_t MaxSymbols = 1024>
    class MarketDataPublisher {
    public:
        /**
         * Initialize the publisher
         */
        MarketDataPublisher() : stats_{} {
            // Pre-initialize all seqlocks (they start with sequence 0)
            // This happens at construction, not on hot path
        }

        /**
         * Register a symbol and get its slot index
         *
         * MUST BE CALLED BEFORE TRADING STARTS
         * This is the only method that allocates or modifies the hash map.
         *
         * @param symbol The symbol to register
         * @return Slot index for this symbol
         */
        std::size_t register_symbol(const Symbol& symbol) {
            std::string key(symbol.data, 8);

            auto it = symbol_to_slot_.find(key);
            if (it != symbol_to_slot_.end()) {
                return it->second;
            }

            if (next_slot_ >= MaxSymbols) {
                throw std::runtime_error("Maximum symbols exceeded");
            }

            std::size_t slot = next_slot_++;
            symbol_to_slot_[key] = slot;
            slot_to_symbol_[slot] = symbol;

            return slot;
        }

        /**
         * Look up slot for symbol (for reader setup)
         */
        [[nodiscard]] std::optional<std::size_t> get_slot(const Symbol& symbol) const {
            std::string key(symbol.data, 8);
            auto it = symbol_to_slot_.find(key);
            if (it != symbol_to_slot_.end()) {
                return it->second;
            }
            return std::nullopt;
        }

        // =========================================================================
        // PUBLISHER INTERFACE (Single writer thread per symbol)
        // =========================================================================

        /**
         * Publish a quote update
         *
         * HOT PATH - Called by feed handler
         *
         * @param slot Symbol slot (from register_symbol)
         * @param quote The quote to publish
         */
        void publish_quote(std::size_t slot, const Quote& quote) noexcept {
            quote_locks_[slot].store(quote);
            ++stats_.quotes_published;
        }

        /**
         * Publish a quote update with latency tracking
         */
        void publish_quote_timed(std::size_t slot, const Quote& quote) noexcept {
            uint64_t start = rdtsc();
            quote_locks_[slot].store(quote);
            uint64_t end = rdtsc();

            ++stats_.quotes_published;
            ++stats_.publish_count;
            // Note: This adds ~20 cycles overhead. Remove in production.
            stats_.publish_latency_sum_ns += (end - start); // Approximate, not calibrated
        }

        /**
         * Publish a trade
         */
        void publish_trade(std::size_t slot, const Trade& trade) noexcept {
            trade_locks_[slot].store(trade);
            ++stats_.trades_published;
        }

        /**
         * Publish market depth
         */
        void publish_depth(std::size_t slot, const MarketDepth& depth) noexcept {
            depth_locks_[slot].store(depth);
            ++stats_.depth_updates;
        }

        // =========================================================================
        // READER INTERFACE (Multiple reader threads)
        // =========================================================================

        /**
         * Read latest quote for a symbol
         *
         * This will spin until a consistent read is achieved.
         * In normal conditions (infrequent writes), this returns immediately.
         *
         * @param slot Symbol slot
         * @return Latest quote
         */
        [[nodiscard]] Quote read_quote(std::size_t slot) const noexcept {
            return quote_locks_[slot].load();
        }

        /**
         * Try to read quote without spinning
         *
         * Use this when you can't afford ANY latency variation.
         * If write is in progress, returns nullopt.
         *
         * @param slot Symbol slot
         * @return Quote if read succeeded, nullopt if write in progress
         */
        [[nodiscard]] std::optional<Quote> try_read_quote(std::size_t slot) const noexcept {
            Quote quote;
            if (quote_locks_[slot].try_load(quote)) {
                return quote;
            }
            return std::nullopt;
        }

        /**
         * Read quote with retry statistics
         *
         * For benchmarking and monitoring.
         */
        [[nodiscard]] Quote read_quote_tracked(std::size_t slot, ReaderStats& stats) const noexcept {
            uint64_t retries = 0;
            Quote quote;

            while (!quote_locks_[slot].try_load(quote)) {
                ++retries;
            }

            ++stats.successful_reads;
            stats.total_retries += retries;
            if (retries > stats.max_retries) {
                stats.max_retries = retries;
            }
            if (retries > 0) {
                ++stats.failed_reads;
            }

            return quote;
        }

        /**
         * Read latest trade
         */
        [[nodiscard]] Trade read_trade(std::size_t slot) const noexcept {
            return trade_locks_[slot].load();
        }

        /**
         * Read market depth
         */
        [[nodiscard]] MarketDepth read_depth(std::size_t slot) const noexcept {
            return depth_locks_[slot].load();
        }

        /**
         * Check if quote has changed since last read
         *
         * Useful for strategies that only want to act on new data.
         *
         * @param slot Symbol slot
         * @param last_seq Last sequence number seen
         * @return Current sequence (compare with last_seq to detect change)
         */
        [[nodiscard]] std::size_t quote_sequence(std::size_t slot) const noexcept {
            return quote_locks_[slot].sequence();
        }

        // =========================================================================
        // MONITORING
        // =========================================================================

        [[nodiscard]] const PublisherStats& stats() const noexcept {
            return stats_;
        }

        [[nodiscard]] std::size_t symbol_count() const noexcept {
            return next_slot_;
        }

    private:
        // Seqlocks for each data type, per symbol
        std::array<Seqlock<Quote>, MaxSymbols> quote_locks_;
        std::array<Seqlock<Trade>, MaxSymbols> trade_locks_;
        std::array<Seqlock<MarketDepth>, MaxSymbols> depth_locks_;

        // Symbol mapping (not accessed on hot path)
        std::unordered_map<std::string, std::size_t> symbol_to_slot_;
        std::array<Symbol, MaxSymbols> slot_to_symbol_;
        std::size_t next_slot_ = 0;

        // Statistics
        PublisherStats stats_;
    };

/**
 * @brief Convenience class for a single-symbol seqlock publisher
 *
 * When you only need to publish one data stream (e.g., one instrument
 * per feed handler thread), this is more efficient than the multi-symbol
 * version.
 */
    template <typename T>
    class SinglePublisher {
        static_assert(std::is_trivially_copyable_v<T>, "T must be trivially copyable");

    public:
        /**
         * Publish new data (writer thread)
         */
        void publish(const T& data) noexcept {
            lock_.store(data);
        }

        /**
         * Read latest data (reader threads)
         */
        [[nodiscard]] T read() const noexcept {
            return lock_.load();
        }

        /**
         * Non-blocking read attempt
         */
        [[nodiscard]] bool try_read(T& out) const noexcept {
            return lock_.try_load(out);
        }

        /**
         * Get current sequence number
         */
        [[nodiscard]] std::size_t sequence() const noexcept {
            return lock_.sequence();
        }

    private:
        Seqlock<T> lock_;
    };

/**
 * @brief Callback-based market data subscriber
 *
 * Alternative interface for strategies that prefer callbacks
 * over polling.
 *
 * NOTE: In real HFT, polling is often preferred because:
 * 1. Lower latency (no function call overhead)
 * 2. More predictable timing
 * 3. Strategy controls when to check for updates
 */
    template <std::size_t MaxSymbols = 1024>
    class MarketDataSubscriber {
    public:
        using QuoteCallback = std::function<void(std::size_t slot, const Quote&)>;

        explicit MarketDataSubscriber(const MarketDataPublisher<MaxSymbols>& publisher)
                : publisher_(publisher)
        {}

        /**
         * Register callback for quote updates
         */
        void on_quote(std::size_t slot, QuoteCallback callback) {
            callbacks_[slot] = std::move(callback);
            last_seq_[slot] = 0;
        }

        /**
         * Poll for updates and invoke callbacks
         *
         * Call this in your event loop.
         */
        void poll() {
            for (const auto& [slot, callback] : callbacks_) {
                std::size_t current_seq = publisher_.quote_sequence(slot);
                if (current_seq != last_seq_[slot] && !(current_seq & 1)) {
                    Quote quote = publisher_.read_quote(slot);
                    last_seq_[slot] = current_seq;
                    callback(slot, quote);
                }
            }
        }

    private:
        const MarketDataPublisher<MaxSymbols>& publisher_;
        std::unordered_map<std::size_t, QuoteCallback> callbacks_;
        std::unordered_map<std::size_t, std::size_t> last_seq_;
    };

} // namespace hft