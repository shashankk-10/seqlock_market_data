// Payload types for the seqlock.
//
// Everything here has to stay trivially copyable: a seqlock reader copies the
// payload while the writer may be mid-write, then throws the copy away if the
// sequence moved. That is only safe if the copy cannot run a constructor, take
// a lock or touch a pointer, so the static_assert in seqlock.hpp is the real
// constraint on what can go in this file.
//
// Prices are integer ticks rather than doubles, so that equality means equality
// and there is no rounding to reason about on the compare path.

#pragma once

#include <cstdint>
#include <cstring>
#include <chrono>

namespace hft {

/**
 * Price representation using fixed-point arithmetic
 *
 * WHY NOT DOUBLE?
 * 1. Floating-point comparison is problematic (epsilon issues)
 * 2. Different CPUs may give slightly different results
 * 3. Fixed-point is deterministic and faster for comparison
 * 4. Exchange protocols use integer prices anyway (ITCH, OUCH, etc.)
 *
 * REPRESENTATION:
 * - Stored as int64_t with implied decimal places
 * - price_scale_ indicates multiplier (e.g., 10000 for 4 decimal places)
 * - $123.45 stored as 1234500 with scale 10000
 */
    struct Price {
        int64_t value;          // Price * scale

        static constexpr int64_t SCALE = 10000;  // 4 decimal places

        constexpr Price() : value(0) {}
        constexpr explicit Price(int64_t v) : value(v) {}

        // Construct from double (for convenience, not hot path)
        static Price from_double(double d) {
            return Price(static_cast<int64_t>(d * SCALE));
        }

        [[nodiscard]] double to_double() const {
            return static_cast<double>(value) / SCALE;
        }

        bool operator==(const Price& other) const { return value == other.value; }
        bool operator!=(const Price& other) const { return value != other.value; }
        bool operator<(const Price& other) const { return value < other.value; }
        bool operator>(const Price& other) const { return value > other.value; }
        bool operator<=(const Price& other) const { return value <= other.value; }
        bool operator>=(const Price& other) const { return value >= other.value; }
    };

/**
 * Quantity representation
 *
 * Using int64_t allows for:
 * - Fractional shares (multiply by 1000000)
 * - Crypto quantities with high precision
 * - Large institutional order sizes
 */
    struct Quantity {
        int64_t value;

        static constexpr int64_t SCALE = 1000000;  // 6 decimal places for fractional

        constexpr Quantity() : value(0) {}
        constexpr explicit Quantity(int64_t v) : value(v) {}

        static Quantity from_int(int64_t shares) {
            return Quantity(shares * SCALE);
        }

        [[nodiscard]] int64_t to_int() const {
            return value / SCALE;
        }
    };

/**
 * Symbol identifier
 *
 * DESIGN DECISIONS:
 * 1. Fixed 8 bytes fits in a single register
 * 2. Allows fast comparison (single 64-bit compare)
 * 3. Packed directly into structures (no pointer indirection)
 * 4. Supports tickers like "AAPL", "GOOGL", "BTC-USD"
 */
    struct alignas(8) Symbol {
        char data[8];

        Symbol() { std::memset(data, 0, sizeof(data)); }

        explicit Symbol(const char* str) {
            std::memset(data, 0, sizeof(data));
            std::size_t len = std::strlen(str);
            if (len > sizeof(data)) len = sizeof(data);
            std::memcpy(data, str, len);
        }

        bool operator==(const Symbol& other) const {
            return std::memcmp(data, other.data, sizeof(data)) == 0;
        }
    };

/**
 * High-precision timestamp using RDTSC
 *
 * WHY RDTSC?
 * 1. std::chrono has overhead (~20-50ns per call)
 * 2. RDTSC is a single instruction (~10-20 cycles)
 * 3. Modern CPUs have invariant TSC (constant rate)
 * 4. Perfect for latency measurement
 *
 * CALIBRATION:
 * To convert to nanoseconds, you need the CPU frequency.
 * Many HFT systems calibrate at startup or use /proc/cpuinfo.
 */
    inline uint64_t rdtsc() {
#if defined(__x86_64__) || defined(_M_X64)
        unsigned int lo, hi;
    __asm__ volatile ("rdtsc" : "=a" (lo), "=d" (hi));
    return ((uint64_t)hi << 32) | lo;
#else
        // Fallback for non-x86 (less precise)
        return std::chrono::steady_clock::now().time_since_epoch().count();
#endif
    }

/**
 * Nanosecond timestamp from epoch
 * Used for exchange timestamps and logging
 */
    using Timestamp = uint64_t;

    inline Timestamp now_ns() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()
        ).count();
    }

/**
 * Quote update - Best Bid and Offer (BBO)
 *
 * STRUCTURE SIZE: 64 bytes (fits in single cache line)
 *
 * This is the primary structure distributed via seqlock.
 * Feed handler writes, multiple strategy threads read.
 *
 * FIELD ORDER:
 * - Most frequently accessed fields first (bid_price, ask_price)
 * - Timestamps at the end (less frequently accessed for trading decisions)
 */
    struct alignas(64) Quote {
        // Core pricing data - accessed on every trade decision
        Price bid_price;        // 8 bytes: Best bid price
        Quantity bid_size;      // 8 bytes: Size at best bid
        Price ask_price;        // 8 bytes: Best ask price
        Quantity ask_size;      // 8 bytes: Size at best ask

        // Symbol identification
        Symbol symbol;          // 8 bytes: Instrument identifier

        // Sequence/version for change detection
        uint64_t exchange_seq;  // 8 bytes: Exchange sequence number

        // Timestamps for latency analysis
        Timestamp exchange_ts;  // 8 bytes: When exchange generated this
        Timestamp receive_ts;   // 8 bytes: When we received it

        Quote()
                : bid_price()
                , bid_size()
                , ask_price()
                , ask_size()
                , symbol()
                , exchange_seq(0)
                , exchange_ts(0)
                , receive_ts(0)
        {}

        /**
         * Check if quote is valid for trading
         */
        [[nodiscard]] bool is_valid() const {
            return bid_price.value > 0 &&
                   ask_price.value > 0 &&
                   ask_price.value > bid_price.value &&
                   bid_size.value > 0 &&
                   ask_size.value > 0;
        }

        /**
         * Calculate mid price
         */
        [[nodiscard]] Price mid_price() const {
            return Price((bid_price.value + ask_price.value) / 2);
        }

        /**
         * Calculate spread in price ticks
         */
        [[nodiscard]] int64_t spread() const {
            return ask_price.value - bid_price.value;
        }
    };

// Verify our size assumptions at compile time
    static_assert(sizeof(Quote) == 64, "Quote must be exactly 64 bytes (1 cache line)");
    static_assert(std::is_trivially_copyable_v<Quote>, "Quote must be trivially copyable for seqlock");

/**
 * Trade execution report
 *
 * Published when a trade occurs. Useful for:
 * - Trade-through detection
 * - Volume analysis
 * - Price momentum signals
 */
    struct alignas(64) Trade {
        Price price;            // 8 bytes: Execution price
        Quantity size;          // 8 bytes: Trade size
        Symbol symbol;          // 8 bytes: Instrument
        uint64_t trade_id;      // 8 bytes: Unique trade identifier
        Timestamp exchange_ts;  // 8 bytes: Exchange timestamp
        Timestamp receive_ts;   // 8 bytes: Local receive time
        uint8_t side;           // 1 byte: 'B' = buy aggressor, 'S' = sell aggressor
        uint8_t flags;          // 1 byte: Trade condition flags
        char padding[14];       // Pad to 64 bytes

        Trade()
                : price()
                , size()
                , symbol()
                , trade_id(0)
                , exchange_ts(0)
                , receive_ts(0)
                , side(0)
                , flags(0)
        {
            std::memset(padding, 0, sizeof(padding));
        }
    };

    static_assert(sizeof(Trade) == 64, "Trade must be exactly 64 bytes");
    static_assert(std::is_trivially_copyable_v<Trade>, "Trade must be trivially copyable");

/**
 * Order book level (for depth-of-book data)
 */
    struct PriceLevel {
        Price price;
        Quantity size;
        uint32_t order_count;   // Number of orders at this level
        uint32_t padding;
    };

    static_assert(sizeof(PriceLevel) == 24, "PriceLevel size check");

/**
 * Market depth snapshot (top 5 levels each side)
 *
 * USE CASE: Strategies that need more than just BBO
 * - Market making with layered quotes
 * - Detecting large hidden orders
 * - Order flow imbalance signals
 */
    struct alignas(128) MarketDepth {
        Symbol symbol;
        uint64_t sequence;
        Timestamp timestamp;

        static constexpr size_t MAX_LEVELS = 5;

        PriceLevel bids[MAX_LEVELS];  // Best bid at index 0
        PriceLevel asks[MAX_LEVELS];  // Best ask at index 0

        uint8_t bid_count;  // Actual number of bid levels (0-5)
        uint8_t ask_count;  // Actual number of ask levels (0-5)
        char padding[6];

        MarketDepth()
                : symbol()
                , sequence(0)
                , timestamp(0)
                , bids{}
                , asks{}
                , bid_count(0)
                , ask_count(0)
        {
            std::memset(padding, 0, sizeof(padding));
        }
    };

    static_assert(std::is_trivially_copyable_v<MarketDepth>, "MarketDepth must be trivially copyable");

} // namespace hft
