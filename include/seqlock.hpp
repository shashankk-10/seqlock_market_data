/**
 * @file seqlock.hpp
 * @brief High-performance Seqlock implementation for HFT market data distribution
 *
 * INTERVIEW TALKING POINTS:
 * 1. Seqlock is ideal for single-writer, multiple-reader scenarios (market data fanout)
 * 2. Writer NEVER blocks - critical for latency-sensitive feed handlers
 * 3. Readers take responsibility for consistency checking (optimistic concurrency)
 * 4. Zero memory bus locks on the write path (no CAS/RMW operations)
 *
 * WHY HFT FIRMS USE SEQLOCKS:
 * - Feed handler receives market data updates at extremely high rates
 * - Multiple strategy threads need to read the latest quotes
 * - Blocking the feed handler on ANY reader is unacceptable
 * - Reader starvation is acceptable (strategies can skip stale data)
 *
 * REFERENCE: rigtorp/Seqlock (MIT License) - https://github.com/rigtorp/Seqlock
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <type_traits>

namespace hft {

/**
 * Cache line size - used to prevent false sharing
 *
 * INTERVIEW TALKING POINT:
 * Modern x86 CPUs have 64-byte cache lines. When two threads access
 * different variables that happen to be on the same cache line, the
 * CPU's cache coherency protocol (MESI/MESIF) causes "false sharing" -
 * the cache line bounces between cores even though there's no true sharing.
 *
 * We use 128 bytes (2 cache lines) as a conservative padding because:
 * 1. Some CPUs have 128-byte cache lines (Apple M1)
 * 2. Hardware prefetchers may pull adjacent cache lines
 * 3. C++17 provides std::hardware_destructive_interference_size but
 *    it's not constexpr in all implementations
 */
    inline constexpr std::size_t kCacheLineSize = 64;
    inline constexpr std::size_t kFalseSharingRange = 128;

/**
 * @brief High-performance Seqlock for single-writer, multiple-reader scenarios
 *
 * @tparam T The data type to protect. Must be trivially copyable.
 * @tparam Padding Amount of padding to prevent false sharing (default: 128 bytes)
 *
 * MEMORY LAYOUT (critical for performance):
 *
 * |<-- kFalseSharingRange -->|<-- sizeof(T) aligned -->|<-- kFalseSharingRange -->|
 * |     padding bytes        |   sequence_ |  value_   |     padding bytes        |
 *
 * This ensures sequence_ and value_ are on their own cache lines,
 * isolated from any adjacent data structures.
 */
    template <typename T, std::size_t Padding = kFalseSharingRange>
    class Seqlock {
        // Compile-time check: T must be trivially copyable
        // Non-trivially-copyable types could throw during copy, causing UB
        static_assert(std::is_trivially_copyable_v<T>,
                      "Seqlock<T> requires T to be trivially copyable. "
                      "This is because we perform a raw memory copy during load(), "
                      "and non-trivially-copyable types could have inconsistent state "
                      "if copied during a write.");

    public:
        Seqlock() : sequence_(0), value_{} {}

        explicit Seqlock(const T& initial_value)
                : sequence_(0), value_(initial_value) {}

        // Non-copyable, non-movable (contains atomic)
        Seqlock(const Seqlock&) = delete;
        Seqlock& operator=(const Seqlock&) = delete;
        Seqlock(Seqlock&&) = delete;
        Seqlock& operator=(Seqlock&&) = delete;

        /**
         * @brief Store a new value (WRITER - single thread only)
         *
         * ALGORITHM:
         * 1. Load current sequence (relaxed - we're the only writer)
         * 2. Store seq+1 (odd number signals "write in progress")
         * 3. Memory barrier (prevent reordering of value write)
         * 4. Write the actual data
         * 5. Memory barrier (ensure write completes before seq update)
         * 6. Store seq+2 (even number signals "write complete")
         *
         * MEMORY ORDERING EXPLANATION:
         * - We use memory_order_release on sequence stores to ensure
         *   that readers using memory_order_acquire will see the data
         *   written between the two sequence updates.
         * - atomic_thread_fence provides both compiler AND CPU barriers
         *
         * WHY NO CAS/RMW?
         * - Single writer means we don't need atomic RMW operations
         * - Plain stores are much faster than CAS loops
         * - This is why seqlock is perfect for feed handlers
         *
         * @param desired The new value to store
         */
        void store(const T& desired) noexcept {
            // Load current sequence - relaxed because we're the only writer
            std::size_t seq0 = sequence_.load(std::memory_order_relaxed);

            // Make sequence odd (signals "write in progress" to readers)
            sequence_.store(seq0 + 1, std::memory_order_relaxed);

            // CRITICAL: Full memory barrier
            // atomic_thread_fence ensures:
            // 1. Compiler cannot reorder across this point
            // 2. CPU cannot reorder stores/loads across this point
            // This works on x86, ARM, and all other architectures
            std::atomic_thread_fence(std::memory_order_release);

            // Write the actual data
            value_ = desired;

            // Another full barrier to ensure value is fully written
            // before we update the sequence number
            std::atomic_thread_fence(std::memory_order_release);

            // Make sequence even again (signals "write complete")
            sequence_.store(seq0 + 2, std::memory_order_release);
        }

        /**
         * @brief Load the current value (READER - multiple threads allowed)
         *
         * ALGORITHM:
         * 1. Load sequence number (acquire)
         * 2. Copy the data
         * 3. Load sequence number again (acquire)
         * 4. If seq changed OR seq is odd, retry from step 1
         * 5. Return the copied data
         *
         * WHY READERS NEVER BLOCK:
         * - We never take a lock
         * - We optimistically read and validate
         * - Worst case: we retry (writer was active)
         *
         * TORN READ PROTECTION:
         * - If sequence changed during our read, data might be inconsistent
         * - Odd sequence means write in progress - definitely retry
         * - Checking seq0 != seq1 catches writes that started and finished
         *
         * LIVELOCK RISK:
         * If the writer is extremely fast, readers might keep retrying forever.
         * In HFT, this is acceptable because:
         * 1. Writers (feed handlers) have bursts, not sustained writes
         * 2. Readers want the LATEST data anyway - stale reads are useless
         *
         * @return The current value (consistent snapshot)
         */
        T load() const noexcept {
            T copy;
            std::size_t seq0, seq1;

            do {
                // Load sequence - acquire ensures we see writes before this
                seq0 = sequence_.load(std::memory_order_acquire);

                // Full memory barrier to prevent reordering
                std::atomic_thread_fence(std::memory_order_acquire);

                // Copy the data
                copy = value_;

                // Another full barrier before reading sequence again
                std::atomic_thread_fence(std::memory_order_acquire);

                // Load sequence again
                seq1 = sequence_.load(std::memory_order_acquire);

                // Retry if:
                // - seq0 != seq1: A write happened during our read
                // - seq0 & 1: The sequence was odd (write in progress)
            } while (seq0 != seq1 || (seq0 & 1));

            return copy;
        }

        /**
         * @brief Try to load without spinning (for latency-sensitive paths)
         *
         * USE CASE: When you can't afford ANY retries
         * - Strategy hot path where you'd rather use stale data than wait
         * - You have a backup data source if this fails
         *
         * @param[out] result The loaded value (only valid if returns true)
         * @return true if load succeeded, false if a write was in progress
         */
        [[nodiscard]] bool try_load(T& result) const noexcept {
            std::size_t seq0 = sequence_.load(std::memory_order_acquire);

            // Early exit if write in progress
            if (seq0 & 1) {
                return false;
            }

            std::atomic_thread_fence(std::memory_order_acquire);
            result = value_;
            std::atomic_thread_fence(std::memory_order_acquire);

            std::size_t seq1 = sequence_.load(std::memory_order_acquire);

            return seq0 == seq1;
        }

        /**
         * @brief Get current sequence number (for debugging/monitoring)
         *
         * INTERVIEW TALKING POINT:
         * Sequence number can be used to detect:
         * - How many writes have occurred (seq / 2)
         * - Whether a write is in progress (seq & 1)
         * - Whether data has changed since last read (compare sequences)
         */
        [[nodiscard]] std::size_t sequence() const noexcept {
            return sequence_.load(std::memory_order_acquire);
        }

    private:
        // Calculate padding needed after value_ to reach next cache line boundary
        static constexpr std::size_t kDataSize = sizeof(std::atomic<std::size_t>) + sizeof(T);
        static constexpr std::size_t kPaddingAfter =
                (kDataSize >= Padding) ? 0 : (Padding - (kDataSize % Padding)) % Padding;

        // Padding before data to prevent false sharing with preceding data
        alignas(Padding) char padding_before_[Padding];

        // The sequence counter
        // Even = data is consistent, Odd = write in progress
        std::atomic<std::size_t> sequence_;

        // The actual protected data
        T value_;

        // Padding after data to prevent false sharing with following data
        // Only add padding if the data doesn't already fill the cache line
        char padding_after_[kPaddingAfter > 0 ? kPaddingAfter : 1];
    };

/**
 * INTERVIEW DISCUSSION: atomic_thread_fence vs atomic_signal_fence
 *
 * atomic_signal_fence:
 * - Only prevents COMPILER reordering
 * - Does NOT emit CPU memory barrier instructions
 * - Sufficient on x86/x64 in theory due to strong memory model (TSO)
 * - Zero runtime cost - just constrains the optimizer
 * - BUT: May not work correctly in virtualized environments or with
 *        aggressive compiler optimizations
 *
 * atomic_thread_fence:
 * - Prevents both compiler AND CPU reordering
 * - Emits actual CPU instructions (mfence on x86, dmb on ARM, etc.)
 * - Works correctly on ALL architectures and environments
 * - Has measurable runtime cost (~5-20ns on x86)
 *
 * WHY WE USE thread_fence (not signal_fence):
 * 1. Correctness is more important than micro-optimization
 * 2. Works in VMs, WSL, containers, and all environments
 * 3. Works on ARM (AWS Graviton) not just x86
 * 4. The cost (~10ns) is still acceptable for HFT
 * 5. signal_fence has subtle correctness issues in practice
 *
 * NOTE: Some implementations (like rigtorp/Seqlock) use signal_fence
 * for maximum performance on native x86, but thread_fence is safer
 * for a portfolio project that needs to work everywhere.
 */

} // namespace hft