// Tests for the seqlock and the publisher.
//
// - Single-thread checks: initial state, store then load, the sequence count,
//   try_load, and the publisher's symbol slots.
// - The concurrent check: one writer thread stores quotes as fast as it can
//   while reader threads load them. Every field of a test quote is derived from
//   one number, so a copy that mixes two writes (a torn read) is easy to spot.
//   No reader may ever get a torn copy back, and each reader must see the
//   quotes in order.
// - As a control, the test also counts torn copies among the ones try_load
//   rejected. Those show the checker can see tearing when it happens.
//
// CHECK is used instead of assert(), so the checks still run in a Release
// build, where NDEBUG turns assert() into nothing.

#include "market_data_publisher.hpp"
#include "market_data_types.hpp"
#include "seqlock.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

using namespace hft;

static int g_failures = 0;

#define CHECK(condition)                                                  \
    do {                                                                  \
        if (!(condition)) {                                               \
            ++g_failures;                                                 \
            std::printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__,      \
                        #condition);                                      \
        }                                                                 \
    } while (0)

// A quote whose fields all come from n.
static Quote make_quote(std::uint64_t n) {
    std::int64_t value = static_cast<std::int64_t>(n);
    Quote quote;
    quote.bid_price = Price(value);
    quote.bid_size = Quantity(value + 1);
    quote.ask_price = Price(value + 2);
    quote.ask_size = Quantity(value + 3);
    quote.exchange_seq = n;
    quote.exchange_ts = n + 5;
    quote.receive_ts = n + 6;
    return quote;
}

// True if every field matches the same n, so the copy came from one write.
static bool is_whole(const Quote& quote) {
    std::uint64_t n = quote.exchange_seq;
    std::int64_t value = static_cast<std::int64_t>(n);
    return quote.bid_price.value == value &&
           quote.bid_size.value == value + 1 &&
           quote.ask_price.value == value + 2 &&
           quote.ask_size.value == value + 3 &&
           quote.exchange_ts == n + 5 &&
           quote.receive_ts == n + 6;
}

static void test_initial_state() {
    std::printf("initial state\n");
    Seqlock<Quote> lock;
    CHECK(lock.sequence() == 0);
    Quote quote = lock.load();
    CHECK(quote.bid_price.value == 0);
    CHECK(quote.ask_price.value == 0);
    CHECK(quote.exchange_seq == 0);
}

static void test_store_then_load() {
    std::printf("store then load\n");
    Seqlock<Quote> lock;
    lock.store(make_quote(42));
    CHECK(lock.sequence() == 2);  // one finished write

    Quote quote = lock.load();
    CHECK(quote.exchange_seq == 42);
    CHECK(is_whole(quote));

    Quote copy;
    CHECK(lock.try_load(copy));
    CHECK(copy.exchange_seq == 42);
    CHECK(is_whole(copy));

    for (std::uint64_t n = 1; n <= 10; ++n) {
        lock.store(make_quote(n));
    }
    CHECK(lock.sequence() == 22);  // 11 finished writes
    CHECK(lock.load().exchange_seq == 10);
}

static void test_other_payloads() {
    std::printf("trade and depth payloads\n");
    Seqlock<Trade> trade_lock;
    Trade trade;
    trade.trade_id = 7;
    trade.price = Price(1234500);
    trade.side = 'B';
    trade_lock.store(trade);
    Trade trade_copy = trade_lock.load();
    CHECK(trade_copy.trade_id == 7);
    CHECK(trade_copy.price.value == 1234500);
    CHECK(trade_copy.side == 'B');

    Seqlock<MarketDepth> depth_lock;
    MarketDepth depth;
    depth.bid_count = 2;
    depth.bids[1].price = Price(99);
    depth.asks[4].size = Quantity(5);
    depth_lock.store(depth);
    MarketDepth depth_copy = depth_lock.load();
    CHECK(depth_copy.bid_count == 2);
    CHECK(depth_copy.bids[1].price.value == 99);
    CHECK(depth_copy.asks[4].size.value == 5);
}

static void test_publisher_slots() {
    std::printf("publisher slots\n");
    MarketDataPublisher<8> publisher;
    std::size_t aapl = publisher.register_symbol(Symbol("AAPL"));
    std::size_t msft = publisher.register_symbol(Symbol("MSFT"));
    CHECK(aapl == 0);
    CHECK(msft == 1);
    CHECK(publisher.register_symbol(Symbol("AAPL")) == aapl);  // same slot again
    CHECK(publisher.symbol_count() == 2);
    CHECK(publisher.get_slot(Symbol("MSFT")).value_or(99) == msft);
    CHECK(!publisher.get_slot(Symbol("GOOG")).has_value());

    publisher.publish_quote(msft, make_quote(5));
    CHECK(publisher.read_quote(msft).exchange_seq == 5);
    CHECK(publisher.read_quote(aapl).exchange_seq == 0);  // untouched
    CHECK(publisher.quote_sequence(msft) == 2);
    CHECK(publisher.stats().quotes_published == 1);

    std::optional<Quote> quote = publisher.try_read_quote(msft);
    CHECK(quote.has_value());
    CHECK(quote.has_value() && quote->exchange_seq == 5);
}

static void test_no_torn_reads() {
    constexpr std::uint64_t kWrites = 5'000'000;
    constexpr int kReaders = 3;
    std::printf("one writer, %d readers, %llu writes\n", kReaders,
                static_cast<unsigned long long>(kWrites));

    // Start from quote 0, which passes is_whole(), so a reader that runs before
    // the first write does not count as torn.
    Seqlock<Quote> lock(make_quote(0));
    std::atomic<int> readers_ready{0};
    std::atomic<bool> writer_done{false};

    struct ReaderCounts {
        std::uint64_t loads = 0;
        std::uint64_t loads_mid_run = 0;  // saw neither the first nor the last value
        std::uint64_t torn_loads = 0;     // must stay 0
        std::uint64_t out_of_order = 0;   // must stay 0
        std::uint64_t try_accepted = 0;
        std::uint64_t try_accepted_torn = 0;  // must stay 0
        std::uint64_t try_rejected_torn = 0;  // the control: expected above 0
    };
    std::vector<ReaderCounts> counts(kReaders);

    std::vector<std::thread> readers;
    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r]() {
            ReaderCounts local;
            std::uint64_t last_seen = 0;
            ++readers_ready;
            while (!writer_done.load(std::memory_order_acquire)) {
                Quote quote = lock.load();
                ++local.loads;
                if (!is_whole(quote)) ++local.torn_loads;
                if (quote.exchange_seq < last_seen) ++local.out_of_order;
                last_seen = quote.exchange_seq;
                if (quote.exchange_seq > 0 && quote.exchange_seq < kWrites) {
                    ++local.loads_mid_run;
                }

                Quote copy = make_quote(0);
                if (lock.try_load(copy)) {
                    ++local.try_accepted;
                    if (!is_whole(copy)) ++local.try_accepted_torn;
                } else if (!is_whole(copy)) {
                    ++local.try_rejected_torn;
                }
            }
            counts[r] = local;
        });
    }

    while (readers_ready.load() < kReaders) {
        std::this_thread::yield();
    }
    for (std::uint64_t n = 1; n <= kWrites; ++n) {
        lock.store(make_quote(n));
    }
    writer_done.store(true, std::memory_order_release);
    for (std::thread& reader : readers) {
        reader.join();
    }

    ReaderCounts total;
    for (const ReaderCounts& c : counts) {
        total.loads += c.loads;
        total.loads_mid_run += c.loads_mid_run;
        total.torn_loads += c.torn_loads;
        total.out_of_order += c.out_of_order;
        total.try_accepted += c.try_accepted;
        total.try_accepted_torn += c.try_accepted_torn;
        total.try_rejected_torn += c.try_rejected_torn;
    }
    std::printf("  load():     %llu copies, %llu while the writer ran, %llu torn, "
                "%llu out of order\n",
                static_cast<unsigned long long>(total.loads),
                static_cast<unsigned long long>(total.loads_mid_run),
                static_cast<unsigned long long>(total.torn_loads),
                static_cast<unsigned long long>(total.out_of_order));
    std::printf("  try_load(): %llu accepted, %llu of them torn; "
                "%llu rejected copies were torn (the control)\n",
                static_cast<unsigned long long>(total.try_accepted),
                static_cast<unsigned long long>(total.try_accepted_torn),
                static_cast<unsigned long long>(total.try_rejected_torn));

    CHECK(lock.sequence() == 2 * kWrites);
    CHECK(lock.load().exchange_seq == kWrites);
    CHECK(total.loads_mid_run > 0);  // the readers really overlapped the writer
    CHECK(total.torn_loads == 0);
    CHECK(total.out_of_order == 0);
    CHECK(total.try_accepted_torn == 0);
}

int main() {
    test_initial_state();
    test_store_then_load();
    test_other_payloads();
    test_publisher_slots();
    test_no_torn_reads();

    if (g_failures > 0) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
