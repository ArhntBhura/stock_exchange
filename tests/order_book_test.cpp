#include "matching/order_book.h"

#include <initializer_list>
#include <limits>

#include "check.h"

using namespace exchange::matching;

using Book = OrderBook<32, 16, 128, 8>;
constexpr auto symbol = exchange::core::make_symbol("ABC");

struct Fill {
  OrderId buy;
  OrderId sell;
  Price price;
  Quantity qty;
};

// Compares every trade with the expected counterparties, price and size.
static void trades(std::span<const Event> events,
                   std::initializer_list<Fill> expected) {
  auto it = expected.begin();
  for (const Event &event : events) {
    if (event.type != EventType::TRADE) {
      continue;
    }
    check(it != expected.end());
    const auto &trade = event.payload.trade;
    check(trade.buy_order_id == it->buy && trade.sell_order_id == it->sell);
    check(trade.price == it->price && trade.qty == it->qty);
    ++it;
  }
  check(it == expected.end());
}

// Checks that a rejected command produced no other effects in its event batch.
static void rejection(std::span<const Event> events, ReasonCode reason) {
  check(events.size() == 1 && events.front().type == EventType::ORDER_REJECTED);
  check(events.front().payload.order_rejected.reason_code == reason);
}

// Sweeps two prices after a reduction, an increase and a price change.
static void test_priority() {
  Book book(symbol);
  book.add_order(1, Side::SELL, 101, 2, OrderType::GTC, 1, 1);
  book.add_order(2, Side::SELL, 100, 5, OrderType::LIMIT, 2, 1);
  book.add_order(3, Side::SELL, 100, 3, OrderType::LIMIT, 3, 1);
  book.add_order(4, Side::SELL, 100, 2, OrderType::LIMIT, 4, 1);
  book.add_order(5, Side::SELL, 101, 3, OrderType::LIMIT, 5, 1);
  book.modify_order(2, 3, 100, 6);
  book.modify_order(3, 4, 100, 7);
  book.modify_order(1, 2, 100, 8);
  auto events = book.add_order(6, Side::BUY, 102, 12, OrderType::LIMIT, 9, 2);
  trades(events, {{6, 2, 100, 3}, {6, 4, 100, 2}, {6, 3, 100, 4},
                  {6, 1, 100, 2}, {6, 5, 101, 1}});
  trades(book.add_order(7, Side::BUY, 0, 2, OrderType::MARKET, 10, 2),
         {{7, 5, 101, 2}});
}

// Checks immediate execution constraints and refreshed iceberg priority.
static void test_immediate_orders() {
  Book book(symbol);
  book.add_order(1, Side::BUY, 10, 6, OrderType::ICEBERG, 1, 1, 0, 2);
  book.add_order(2, Side::BUY, 10, 1, OrderType::LIMIT, 2, 1);
  rejection(book.add_order(3, Side::SELL, 10, 8, OrderType::FOK, 3, 2),
            ReasonCode::FOK_INSUFFICIENT_LIQUIDITY);
  rejection(book.add_order(4, Side::SELL, 10, 1, OrderType::POST_ONLY, 4, 2),
            ReasonCode::POST_ONLY_WOULD_CROSS);
  auto events = book.add_order(5, Side::SELL, 9, 8, OrderType::IOC, 5, 2);
  trades(events, {{1, 5, 10, 2}, {2, 5, 10, 1}, {1, 5, 10, 2}, {1, 5, 10, 2}});
  check(events.back().type == EventType::ORDER_CANCELED);
  check(events.back().payload.order_canceled.canceled_qty == 1);
}

// Checks that parked stops activate only after a qualifying trade.
static void test_stops() {
  Book book(symbol);
  book.add_order(1, Side::BUY, 0, 1, OrderType::STOP, 1, 1, 10);
  book.add_order(2, Side::BUY, 11, 1, OrderType::STOP_LIMIT, 2, 1, 11);
  book.add_order(3, Side::SELL, 10, 1, OrderType::LIMIT, 3, 2);
  book.add_order(4, Side::SELL, 11, 2, OrderType::LIMIT, 4, 2);
  trades(book.add_order(5, Side::BUY, 10, 1, OrderType::LIMIT, 5, 3),
         {{5, 3, 10, 1}, {1, 4, 11, 1}, {2, 4, 11, 1}});
}

// Counts hidden peaks for FOK while preserving FIFO across refreshes.
static void test_hidden_liquidity() {
  Book book(symbol);
  book.add_order(1, Side::SELL, 11, 9, OrderType::ICEBERG, 1, 1, 0, 3);
  book.add_order(2, Side::SELL, 11, 1, OrderType::LIMIT, 2, 1);
  rejection(book.add_order(3, Side::BUY, 10, 2, OrderType::FOK, 3, 2),
            ReasonCode::FOK_INSUFFICIENT_LIQUIDITY);
  trades(book.add_order(4, Side::BUY, 11, 10, OrderType::FOK, 4, 2),
         {{4, 1, 11, 3}, {4, 2, 11, 1}, {4, 1, 11, 3}, {4, 1, 11, 3}});
  check(book.order_count() == 0 && book.level_count() == 0);
  rejection(book.add_order(5, Side::BUY, 0, 2, OrderType::MARKET, 5, 1),
            ReasonCode::BOOK_EMPTY);
}

// Verifies that failed replacements leave the original size and priority intact.
static void test_atomic_modify() {
  OrderBook<5, 2, 16, 1> book(symbol);
  book.add_order(1, Side::BUY, 10, 3, OrderType::POST_ONLY, 1, 1);
  book.add_order(2, Side::BUY, 10, 2, OrderType::LIMIT, 2, 2);
  book.add_order(3, Side::SELL, 11, 1, OrderType::LIMIT, 3, 3);
  rejection(book.modify_order(1, 2, 11), ReasonCode::POST_ONLY_WOULD_CROSS);
  rejection(book.modify_order(1, 2, 0), ReasonCode::NEGATIVE_PRICE);
  rejection(book.modify_order(1, 0, 10), ReasonCode::ZERO_QUANTITY);
  rejection(book.modify_order(1, 2, 9), ReasonCode::LEVEL_POOL_EXHAUSTED);
  rejection(book.add_order(4, Side::BUY, 9, 1, OrderType::LIMIT, 4, 1),
            ReasonCode::LEVEL_POOL_EXHAUSTED);
  trades(book.add_order(4, Side::SELL, 10, 4, OrderType::LIMIT, 5, 3),
         {{1, 4, 10, 3}, {2, 4, 10, 1}});
  check(book.modify_order(2, 2, 9).size() == 3);
  check(book.levels(Side::BUY).back()->price == 9);
  rejection(book.add_order(1, Side::BUY, 9, 1, OrderType::LIMIT, 6, 1),
            ReasonCode::DUPLICATE_ORDER_ID);
}

// Exercises order and stop limits, wide quantity sums and slot reuse.
static void test_pool_limits() {
  OrderBook<3, 2, 16, 1> book(symbol);
  constexpr auto maximum = std::numeric_limits<Quantity>::max();
  book.add_order(1, Side::BUY, 10, maximum, OrderType::LIMIT, 1, 1);
  book.add_order(2, Side::BUY, 10, maximum, OrderType::LIMIT, 2, 2);
  check(book.levels(Side::BUY).back()->total_qty == 2ULL * maximum);
  book.add_order(3, Side::BUY, 0, 1, OrderType::STOP, 3, 2, 15);
  rejection(book.add_order(4, Side::SELL, 0, 1, OrderType::STOP, 4, 1, 9),
            ReasonCode::STOP_CAPACITY_EXCEEDED);
  rejection(book.add_order(4, Side::BUY, 10, 1, OrderType::LIMIT, 4, 1),
            ReasonCode::ORDER_POOL_EXHAUSTED);
  check(book.cancel_order(3).front().type == EventType::ORDER_CANCELED);
  trades(book.add_order(4, Side::SELL, 10, maximum, OrderType::FOK, 4, 1),
         {{1, 4, 10, maximum}});
  check(book.levels(Side::BUY).back()->total_qty == maximum);
  check(book.cancel_order(2).front().type == EventType::ORDER_CANCELED);
  check(book.level_count() == 0 && book.order_count() == 0);
}

// Rejects excessive iceberg and stop fan-out without consuming a single share.
static void test_event_limits() {
  OrderBook<8, 4, 8, 2> book(symbol);
  book.add_order(1, Side::SELL, 10, 100, OrderType::ICEBERG, 1, 1, 0, 1);
  book.add_order(2, Side::BUY, 9, 3, OrderType::LIMIT, 2, 2);
  rejection(book.modify_order(2, 3, 10), ReasonCode::EVENT_CAPACITY_EXCEEDED);
  check(book.levels(Side::BUY).back()->total_qty == 3);
  rejection(book.add_order(3, Side::BUY, 10, 100, OrderType::FOK, 3, 2),
            ReasonCode::EVENT_CAPACITY_EXCEEDED);
  book.add_order(3, Side::BUY, 0, 10, OrderType::STOP, 3, 1, 10);
  rejection(book.add_order(4, Side::BUY, 10, 1, OrderType::LIMIT, 4, 2),
            ReasonCode::EVENT_CAPACITY_EXCEEDED);
  check(book.order_count() == 3);
  check(book.levels(Side::SELL).back()->head->qty == 100);
  check(book.cancel_order(3).front().type == EventType::ORDER_CANCELED);
  auto events = book.add_order(4, Side::BUY, 10, 2, OrderType::FOK, 5, 2);
  check(events.size() == 8);
  trades(events, {{4, 1, 10, 1}, {4, 1, 10, 1}});
  check(events[1].payload.trade.match_id == 1);
}

// Tests buy-before-sell activation, equal triggers and resting stop limits.
static void test_trigger_order() {
  Book book(symbol);
  book.add_order(1, Side::SELL, 0, 1, OrderType::STOP, 1, 1, 10);
  book.add_order(2, Side::BUY, 0, 1, OrderType::STOP, 2, 1, 10);
  book.add_order(3, Side::BUY, 0, 1, OrderType::STOP, 3, 1, 10);
  book.add_order(4, Side::BUY, 8, 1, OrderType::STOP_LIMIT, 4, 1, 9);
  book.add_order(5, Side::SELL, 10, 3, OrderType::LIMIT, 5, 2);
  trades(book.add_order(6, Side::BUY, 10, 1, OrderType::LIMIT, 6, 3),
         {{6, 5, 10, 1}, {2, 5, 10, 1}, {3, 5, 10, 1}, {4, 1, 8, 1}});
  check(book.order_count() == 0);
}

// Drives a chain where each new print activates the next higher trigger.
static void test_cascade() {
  constexpr unsigned depth = 1024;
  OrderBook<2 * depth + 2, depth + 1, 6 * depth, depth> book(symbol);
  for (unsigned i = 1; i <= depth; ++i) {
    book.add_order(i, Side::BUY, 0, 1, OrderType::STOP, i, 1, i);
  }
  for (unsigned i = 1; i <= depth + 1; ++i) {
    book.add_order(depth + i, Side::SELL, i, 1, OrderType::LIMIT, depth + i, 2);
  }
  auto events = book.add_order(2 * depth + 2, Side::BUY, 1, 1,
                               OrderType::LIMIT, 2 * depth + 2, 3);
  unsigned prints = 0;
  for (const auto &event : events) {
    if (event.type == EventType::TRADE) {
      ++prints;
      check(event.payload.trade.price == prints);
    }
  }
  check(prints == depth + 1 && book.order_count() == 0);
}

// Rejects invalid fields and batches too small to publish an acceptance and rest.
static void test_invalid_orders() {
  Book book(symbol);
  rejection(book.add_order(1, Side::BUY, 0, 1, OrderType::LIMIT, 1, 1),
            ReasonCode::NEGATIVE_PRICE);
  rejection(book.add_order(1, Side::BUY, 10, 0, OrderType::LIMIT, 2, 1),
            ReasonCode::ZERO_QUANTITY);
  rejection(book.add_order(1, Side::BUY, 10, 1, OrderType::ICEBERG, 3, 1, 0, 2),
            ReasonCode::INVALID_ICEBERG_DISPLAY);
  rejection(book.add_order(1, Side::SELL, 10, 1, OrderType::STOP_LIMIT, 4, 1),
            ReasonCode::NEGATIVE_PRICE);
  check(book.order_count() == 0 && book.level_count() == 0);
  OrderBook<1, 1, 1, 0> tiny(symbol);
  rejection(tiny.add_order(1, Side::SELL, 10, 1, OrderType::LIMIT, 1, 1),
            ReasonCode::EVENT_CAPACITY_EXCEEDED);
  check(tiny.order_count() == 0 && tiny.level_count() == 0);
}

// Rejects a cascade that would need a second level before trading at the first.
static void test_stop_level_limit() {
  OrderBook<4, 1, 32, 1> book(symbol);
  book.add_order(1, Side::BUY, 8, 1, OrderType::STOP_LIMIT, 1, 1, 10);
  book.add_order(2, Side::SELL, 10, 2, OrderType::LIMIT, 2, 2);
  rejection(book.add_order(3, Side::BUY, 10, 1, OrderType::LIMIT, 3, 3),
            ReasonCode::LEVEL_POOL_EXHAUSTED);
  check(book.levels(Side::SELL).back()->total_qty == 2);
  check(book.cancel_order(1).front().type == EventType::ORDER_CANCELED);
  trades(book.add_order(3, Side::BUY, 10, 2, OrderType::LIMIT, 4, 3),
         {{3, 2, 10, 2}});
}

// Runs the deterministic order book examples.
int main() {
  test_priority();
  test_immediate_orders();
  test_stops();
  test_hidden_liquidity();
  test_atomic_modify();
  test_pool_limits();
  test_event_limits();
  test_trigger_order();
  test_cascade();
  test_invalid_orders();
  test_stop_level_limit();
}
