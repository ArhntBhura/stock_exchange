#include "matching/matching_engine.h"

#include <array>
#include <memory>

#include "check.h"

using namespace exchange;
using namespace exchange::matching;

// Checks price priority, event order and counter ownership with two symbols.
int main() {
  auto engine = std::make_unique<MatchingEngine<16, 8, 32, 4>>();
  constexpr auto symbol = core::make_symbol("ABC");
  engine->prepare_symbols(std::array{symbol, core::make_symbol("XYZ")});
  constexpr auto price = 12 * core::PRICE_SCALE;
  InboundOrder sell{.symbol = symbol,
                    .order_id = 1,
                    .side = Side::SELL,
                    .price = price,
                    .qty = 10,
                    .timestamp = 1,
                    .participant_id = 11};
  auto events = engine->process_order(sell);
  check(events.size() == 2);
  check(events[0].type == EventType::ORDER_ACCEPTED);
  check(events[0].payload.order_accepted.sequence_number == 1);
  check(events[1].type == EventType::ORDER_RESTED);
  check(events[1].payload.order_rested.sequence_number == 2);

  InboundOrder other = sell;
  other.symbol = core::make_symbol("XYZ");
  other.order_id = 2;
  other.timestamp = 2;
  events = engine->process_order(other);
  check(events.size() == 2);
  check(events[0].type == EventType::ORDER_ACCEPTED);
  check(events[0].payload.order_accepted.sequence_number == 3);
  check(events[1].type == EventType::ORDER_RESTED);
  check(events[1].payload.order_rested.sequence_number == 4);

  sell.action = RequestAction::MODIFY;
  sell.qty = 7;
  sell.timestamp = 3;
  events = engine->process_order(sell);
  check(events.size() == 1 && events[0].type == EventType::ORDER_REDUCED);
  check(events[0].payload.order_reduced.sequence_number == 5);
  check(events[0].payload.order_reduced.new_qty == 7);

  InboundOrder buy{.symbol = symbol,
                   .order_id = 3,
                   .side = Side::BUY,
                   .price = price + 1,
                   .qty = 9,
                   .timestamp = 4,
                   .participant_id = 22};
  events = engine->process_order(buy);
  check(events.size() == 5);
  check(events[0].type == EventType::ORDER_ACCEPTED);
  check(events[0].payload.order_accepted.sequence_number == 6);
  check(events[1].type == EventType::TRADE);
  const auto &trade = events[1].payload.trade;
  check(trade.sequence_number == 7 && trade.timestamp == 4);
  check(trade.buy_order_id == 3 && trade.sell_order_id == 1);
  check(trade.price == price && trade.qty == 7 && trade.symbol == symbol);
  check(events[2].type == EventType::ORDER_FILLED);
  const auto &fill = events[2].payload.order_filled;
  check(fill.sequence_number == 8 && fill.order_id == 1 && fill.filled_qty == 7);
  check(events[3].type == EventType::ORDER_PARTIALLY_FILLED);
  const auto &partial = events[3].payload.order_partially_filled;
  check(partial.sequence_number == 9 && partial.order_id == 3);
  check(partial.filled_qty == 7 && partial.remaining_qty == 2);
  check(events[4].type == EventType::ORDER_RESTED);
  check(events[4].payload.order_rested.sequence_number == 10);
  check(events[4].payload.order_rested.qty == 2);

  buy.action = RequestAction::CANCEL;
  buy.timestamp = 5;
  events = engine->process_order(buy);
  check(events.size() == 1 && events[0].type == EventType::ORDER_CANCELED);
  check(events[0].payload.order_canceled.sequence_number == 11);
  check(events[0].payload.order_canceled.canceled_qty == 2);

  sell.symbol = core::make_symbol("UNKNOWN");
  sell.action = RequestAction::ADD;
  events = engine->process_order(sell);
  check(events.size() == 1 && events[0].type == EventType::ORDER_REJECTED);
  check(events[0].payload.order_rejected.reason_code == ReasonCode::UNKNOWN_SYMBOL);
  check(events[0].payload.order_rejected.sequence_number == 12);
  check(engine->find_book(sell.symbol) == nullptr);

  auto book = std::make_unique<OrderBook<8, 4, 8, 4>>(symbol);
  events = book->cancel_order(1);
  check(events.size() == 1 && events[0].type == EventType::ORDER_REJECTED);
  check(events[0].payload.order_rejected.sequence_number == 1);
}
