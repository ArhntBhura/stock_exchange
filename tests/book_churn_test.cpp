#include "matching/order_book.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <random>
#include <vector>

#include "check.h"

using namespace exchange::matching;

using Book = OrderBook<16, 16, 48, 4>;
constexpr auto symbol = exchange::core::make_symbol("ABC");

struct Limit {
  OrderId id;
  Side side;
  Price price;
  Quantity qty;
};

// Finds the earliest order at the best price by scanning arrival order.
static std::size_t best(const std::vector<Limit> &orders, Side side) {
  std::size_t index = orders.size();
  for (std::size_t i = 0; i < orders.size(); ++i) {
    if (orders[i].side != side) {
      continue;
    }
    if (index == orders.size() ||
        (side == Side::BUY && orders[i].price > orders[index].price) ||
        (side == Side::SELL && orders[i].price < orders[index].price)) {
      index = i;
    }
  }
  return index;
}

// Matches a limit against the reference list and checks each reported trade.
static void match(std::vector<Limit> &orders, Limit incoming,
                  std::span<const Event> events, MatchId &next_match) {
  const bool buy = incoming.side == Side::BUY;
  std::size_t index = 0;
  while (incoming.qty) {
    auto pos = best(orders, buy ? Side::SELL : Side::BUY);
    if (pos == orders.size()) {
      break;
    }
    Limit &resting = orders[pos];
    if (buy ? resting.price > incoming.price : resting.price < incoming.price) {
      break;
    }
    while (index < events.size() && events[index].type != EventType::TRADE) {
      ++index;
    }
    check(index < events.size());
    const auto &trade = events[index++].payload.trade;
    const Quantity qty = std::min(incoming.qty, resting.qty);
    check(trade.match_id == next_match++ && trade.symbol == symbol);
    check(trade.price == resting.price && trade.qty == qty);
    check(trade.buy_order_id == (buy ? incoming.id : resting.id));
    check(trade.sell_order_id == (buy ? resting.id : incoming.id));
    incoming.qty -= qty;
    resting.qty -= qty;
    if (!resting.qty) {
      orders.erase(orders.begin() + pos);
    }
  }
  for (; index < events.size(); ++index) {
    check(events[index].type != EventType::TRADE);
  }
  if (incoming.qty) {
    orders.push_back(incoming);
  }
}

// Checks the complete sorted depth, both FIFO directions and pool ownership.
static void verify(const Book &book, const std::vector<Limit> &orders) {
  std::size_t live = 0;
  std::size_t levels = 0;
  for (Side side : {Side::BUY, Side::SELL}) {
    const auto prices = book.levels(side);
    const auto top = best(orders, side);
    check(prices.empty() == (top == orders.size()));
    if (!prices.empty()) {
      check(prices.back()->price == orders[top].price);
    }
    Price prior = 0;
    for (const Level *level : prices) {
      ++levels;
      check(!prior || (side == Side::BUY ? level->price > prior
                                        : level->price < prior));
      prior = level->price;
      const Order *current = level->head;
      const Order *previous = nullptr;
      std::uint64_t total = 0;
      unsigned count = 0;
      for (const auto &expected : orders) {
        if (expected.side != side || expected.price != level->price) {
          continue;
        }
        check(current && current->id == expected.id);
        check(current->parent_level == level && current->prev == previous);
        check(current->side == side && current->price == expected.price);
        check(current->qty == expected.qty && current->display_qty == expected.qty);
        total += expected.qty;
        previous = current;
        current = current->next;
        ++count;
      }
      check(!current && previous == level->tail);
      check(count && level->order_count == count && level->total_qty == total);
      live += count;
    }
  }
  check(live == orders.size() && live == book.order_count());
  check(levels == book.level_count());
}

// Runs a deterministic mix of new limits, cancellations and replacements.
static void trace(unsigned seed) {
  std::mt19937 random(seed);
  Book book(symbol);
  std::vector<Limit> orders;
  OrderId next_id = 1;
  MatchId next_match = 1;
  for (Timestamp time = 1; time <= 20'000; ++time) {
    const auto action = random() % 10;
    const Price price = 100 + random() % 31;
    const Quantity qty = 1 + random() % 20;
    std::span<const Event> events;
    if (orders.empty() || (orders.size() < 16 && action < 5)) {
      Limit incoming{next_id++, random() % 2 ? Side::BUY : Side::SELL, price, qty};
      events = book.add_order(incoming.id, incoming.side, price, qty,
                              OrderType::LIMIT, time, 1);
      check(!events.empty() && events.front().type == EventType::ORDER_ACCEPTED);
      match(orders, incoming, events, next_match);
    } else {
      const auto pos = random() % orders.size();
      Limit order = orders[pos];
      if (action < 7) {
        events = book.cancel_order(order.id, time);
        check(events.size() == 1 && events[0].type == EventType::ORDER_CANCELED);
        check(events[0].payload.order_canceled.canceled_qty == order.qty);
        orders.erase(orders.begin() + pos);
      } else {
        const auto new_price = action == 7 ? order.price : price;
        events = book.modify_order(order.id, qty, new_price, time);
        if (order.price == new_price && qty <= order.qty) {
          check(events.size() == (qty == order.qty ? 0U : 1U));
          if (!events.empty()) {
            check(events.front().type == EventType::ORDER_REDUCED);
          }
          orders[pos].qty = qty;
        } else {
          check(!events.empty() && events.front().type == EventType::ORDER_CANCELED);
          orders.erase(orders.begin() + pos);
          order.price = new_price;
          order.qty = qty;
          match(orders, order, events, next_match);
        }
      }
    }
    verify(book, orders);
  }
  check(next_id > 16 * 100);
}

// Exercises aligned slot reuse and churns unique prices, stops and IDs.
static void churn() {
  exchange::core::MemoryPool<Order, 1> pool;
  auto *slot = std::construct_at(pool.allocate());
  check(reinterpret_cast<std::uintptr_t>(slot) % alignof(Order) == 0);
  check(pool.allocate() == nullptr);
  pool.deallocate(slot);
  auto *again = std::construct_at(pool.allocate());
  check(again == slot && pool.size() == 1);
  pool.deallocate(again);
  Book book(symbol);
  for (OrderId i = 1; i <= 4000; ++i) {
    const auto type = i % 2 ? OrderType::STOP_LIMIT : OrderType::LIMIT;
    check(!book.add_order(i, Side::BUY, i, 1, type, i, 1, i).empty());
    auto events = book.cancel_order(i);
    check(events.size() == 1 && events.front().type == EventType::ORDER_CANCELED);
    check(book.level_count() == 0 && book.order_count() == 0);
  }
}

// Compares several independent traces against the arrival-order model.
int main() {
  churn();
  for (unsigned seed : {42U, 977U, 1234567U}) {
    trace(seed);
  }
}
