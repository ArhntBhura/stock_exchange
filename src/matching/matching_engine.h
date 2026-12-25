#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <type_traits>

#include "core/types.h"
#include "matching/events.h"
#include "matching/order_book.h"

namespace exchange::matching {

enum class RequestAction : std::uint8_t {
  ADD,
  CANCEL,
  MODIFY,
};

struct InboundOrder {
  RequestAction action{RequestAction::ADD};
  core::Symbol symbol{};
  core::OrderId order_id{0};
  core::Side side{core::Side::BUY};
  core::Price price{0};
  core::Quantity qty{0};
  core::OrderType order_type{core::OrderType::LIMIT};
  core::Timestamp timestamp{0};
  core::ParticipantId participant_id{0};
  core::Price trigger_price{0};
  core::Quantity display_qty{0};
  std::uint32_t request_token{0};
};

static_assert(std::is_trivially_copyable_v<RequestAction>);
static_assert(std::is_trivially_copyable_v<InboundOrder>);

template <
    std::size_t OrderCapacity = development.orders,
    std::size_t LevelCapacity = development.levels,
    std::size_t EventCapacity = development.events,
    std::size_t StopCapacity = development.stops>
class MatchingEngine {
  using Book =
      OrderBook<OrderCapacity, LevelCapacity, EventCapacity, StopCapacity>;

public:
  // Creates books during initialization and locks the trading universe.
  void prepare_symbols(std::span<const core::Symbol> symbols) {
    if (prepared_) {
      return;
    }
    for (const core::Symbol &symbol : symbols) {
      (void)book_for(symbol);
    }
    prepared_ = true;
  }

  // Dispatches a command without creating books after initialization.
  std::span<const Event> process_order(const InboundOrder &order) {
    const auto it = books_.find(order.symbol);
    if (prepared_ && it == books_.end()) {
      rejection_ = Event::make(OrderRejected{++*event_sequence_, order.timestamp,
                                             order.order_id,
                                             ReasonCode::UNKNOWN_SYMBOL});
      return {&rejection_, 1};
    }
    Book &book = it == books_.end() ? book_for(order.symbol) : *it->second;
    switch (order.action) {
    case RequestAction::ADD:
      return book.add_order(order.order_id, order.side, order.price, order.qty,
                            order.order_type, order.timestamp,
                            order.participant_id, order.trigger_price,
                            order.display_qty);
    case RequestAction::CANCEL:
      return book.cancel_order(order.order_id, order.timestamp);
    case RequestAction::MODIFY:
      return book.modify_order(order.order_id, order.qty, order.price,
                               order.timestamp);
    }

    return {};
  }

  [[nodiscard]] const Book *
  find_book(const core::Symbol &symbol) const noexcept {
    const auto book_it = books_.find(symbol);
    if (book_it == books_.end()) {
      return nullptr;
    }
    return book_it->second.get();
  }

private:
  // Creates each symbol's book with the engine's shared event counter.
  Book &book_for(const core::Symbol &symbol) {
    auto [book_it, inserted] = books_.try_emplace(symbol, nullptr);
    if (inserted) {
      book_it->second = std::make_unique<Book>(symbol, event_sequence_.get());
    }
    return *book_it->second;
  }

  std::unique_ptr<core::SequenceNumber> event_sequence_ =
      std::make_unique<core::SequenceNumber>(0);
  std::map<core::Symbol, std::unique_ptr<Book>, core::SymbolLess> books_;
  bool prepared_{false};
  Event rejection_{};
};

} // namespace exchange::matching
