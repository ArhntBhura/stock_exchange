#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "core/memory_pool.h"
#include "core/types.h"
#include "matching/events.h"
#include "matching/level.h"
#include "matching/order.h"

namespace exchange::matching {

struct BookCapacities {
  std::size_t orders;
  std::size_t levels;
  std::size_t events;
  std::size_t stops;
};

inline constexpr BookCapacities development{100'000, 4'096, 32'768, 4'096};
inline constexpr BookCapacities benchmark{1'000'000, 16'384, 262'144, 65'536};

struct PriceLevelView {
  core::Price price{0};
  std::uint64_t qty{0};
};

static_assert(std::is_trivially_copyable_v<PriceLevelView>);

template <
    std::size_t OrderCapacity = development.orders,
    std::size_t LevelCapacity = development.levels,
    std::size_t EventCapacity = development.events,
    std::size_t StopCapacity = development.stops>
class OrderBook {
  static_assert(EventCapacity > 0);
  static_assert(OrderCapacity <= std::numeric_limits<Quantity>::max());
  using Levels = std::vector<Level *>;
  using Stops = std::vector<Order *>;

public:
  // Uses the engine's event counter or a private counter for a standalone book.
  explicit OrderBook(core::Symbol symbol,
                     core::SequenceNumber *event_sequence = nullptr)
      : symbol_(symbol),
        event_sequence_(event_sequence ? *event_sequence : local_sequence_),
        orders_(std::make_unique<Order *[]>(OrderCapacity)),
        event_storage_(std::make_unique<Event[]>(EventCapacity)) {
    bids_.reserve(LevelCapacity);
    asks_.reserve(LevelCapacity);
    stop_buys_.reserve(StopCapacity);
    stop_sells_.reserve(StopCapacity);
    triggered_.reserve(StopCapacity);
  }

  OrderBook(const OrderBook &) = delete;
  OrderBook &operator=(const OrderBook &) = delete;
  OrderBook(OrderBook &&) = delete;
  OrderBook &operator=(OrderBook &&) = delete;

  // Returns the book and its reserved heap storage in bytes.
  [[nodiscard]] std::size_t storage_bytes() const noexcept {
    return sizeof(*this) + order_pool_.storage_bytes + level_pool_.storage_bytes +
           OrderCapacity * sizeof(Order *) + EventCapacity * sizeof(Event) +
           (bids_.capacity() + asks_.capacity()) * sizeof(Level *) +
           (stop_buys_.capacity() + stop_sells_.capacity() +
            triggered_.capacity()) * sizeof(Order *);
  }

  // Reports slots occupied by resting and parked orders.
  [[nodiscard]] std::size_t order_count() const noexcept {
    return order_pool_.size();
  }

  // Reports live price levels on both sides.
  [[nodiscard]] std::size_t level_count() const noexcept {
    return level_pool_.size();
  }

  // Borrows a side's price index in worst-to-best order on the writer thread.
  [[nodiscard]] std::span<const Level *const> levels(Side side) const noexcept {
    return side == Side::BUY ? bids_ : asks_;
  }

  // Validates the whole command before taking a slot or advancing the ID.
  std::span<const Event>
  add_order(core::OrderId order_id, core::Side side, core::Price price,
            core::Quantity qty, core::OrderType order_type,
            core::Timestamp timestamp, core::ParticipantId participant_id,
            core::Price trigger_price = 0, core::Quantity display_qty = 0) {
    reset_events();

    if (const auto reason =
            validate_new_order(order_id, side, price, qty, order_type,
                               trigger_price, display_qty)) {
      emit_rejected(timestamp, order_id, *reason);
      return events();
    }

    const core::Quantity peak_qty =
        order_type == core::OrderType::ICEBERG ? display_qty : 0U;
    if (const auto reason = preflight(side, price, qty, order_type)) {
      emit_rejected(timestamp, order_id, *reason);
      return events();
    }

    Order *order = order_pool_.allocate();
    if (order == nullptr) [[unlikely]] {
      emit_rejected(timestamp, order_id, ReasonCode::ORDER_POOL_EXHAUSTED);
      return events();
    }

    order = std::construct_at(order, Order{
                                         .id = order_id,
                                         .side = side,
                                         .price = price,
                                         .qty = qty,
                                         .original_qty = qty,
                                         .display_qty = qty,
                                         .hidden_qty = 0,
                                         .timestamp = timestamp,
                                         .type = order_type,
                                         .status = core::OrderStatus::NEW,
                                         .participant_id = participant_id,
                                         .trigger_price = trigger_price,
                                         .peak_qty = peak_qty,
                                     });

    prepare_visible_slice(*order);
    last_order_id_ = order_id;
    auto &bucket = orders_[order_id % OrderCapacity];
    order->hash_next = bucket;
    bucket = order;
    execute_command(*order, timestamp);
    return events();
  }

  // Cancels a live order and returns its storage to the pools.
  std::span<const Event> cancel_order(core::OrderId order_id,
                                      core::Timestamp timestamp = 0) {
    reset_events();

    auto *order = find_active_order(order_id);
    if (order == nullptr) {
      emit_rejected(timestamp, order_id, lookup_reject_reason(order_id));
      return events();
    }

    const core::Quantity canceled_qty = order->qty;
    order->status = core::OrderStatus::CANCELED;
    emit_canceled(timestamp, order_id, canceled_qty);
    retire_order(*order);
    return events();
  }

  // Retains priority on reductions and validates replacements before unlinking.
  std::span<const Event> modify_order(core::OrderId order_id,
                                      core::Quantity new_qty,
                                      core::Price new_price,
                                      core::Timestamp timestamp = 0) {
    reset_events();

    Order *order = find_active_order(order_id);
    if (order == nullptr) {
      emit_rejected(timestamp, order_id, lookup_reject_reason(order_id));
      return events();
    }

    if (order->is_stop_order()) {
      emit_rejected(timestamp, order_id, ReasonCode::INVALID_MODIFICATION);
      return events();
    }

    if (new_qty == 0) {
      emit_rejected(timestamp, order_id, ReasonCode::ZERO_QUANTITY);
      return events();
    }

    if (new_price <= 0) {
      emit_rejected(timestamp, order_id, ReasonCode::NEGATIVE_PRICE);
      return events();
    }

    if (new_price == order->price && new_qty < order->qty) {
      reduce_order_quantity(*order, new_qty, timestamp);
      return events();
    }

    if (new_price == order->price && new_qty == order->qty) {
      return events();
    }

    if (const auto reason = preflight(order->side, new_price, new_qty,
                                      order->type, order)) {
      emit_rejected(timestamp, order_id, *reason);
      return events();
    }

    emit_canceled(timestamp, order_id, order->qty);
    unlink_order(*order);
    order->price = new_price;
    order->qty = new_qty;
    order->original_qty = new_qty;
    order->timestamp = timestamp;
    prepare_visible_slice(*order);
    execute_command(*order, timestamp);
    return events();
  }

private:
  // Numbers events in emission order across all books sharing this counter.
  core::SequenceNumber next_sequence() noexcept { return ++event_sequence_; }

  void reset_events() noexcept { event_count_ = 0; }

  [[nodiscard]] std::span<const Event> events() const {
    return std::span<const Event>(event_storage_.get(), event_count_);
  }

  // Reads the best opposing price from the end of the sorted index.
  [[nodiscard]] const Level *
  opposite_best_level(core::Side side) const noexcept {
    const auto &opposite = side == Side::BUY ? asks_ : bids_;
    return opposite.empty() ? nullptr : opposite.back();
  }

  [[nodiscard]] static bool allows_resting(core::OrderType type) noexcept {
    return type == core::OrderType::LIMIT || type == core::OrderType::GTC ||
           type == core::OrderType::ICEBERG ||
           type == core::OrderType::POST_ONLY ||
           type == core::OrderType::STOP_LIMIT;
  }

  [[nodiscard]] bool would_cross(core::Side side,
                                 core::Price price) const noexcept {
    const Level *best_opposite = opposite_best_level(side);
    if (best_opposite == nullptr)
      return false;
    if (side == core::Side::BUY)
      return best_opposite->price <= price;
    return best_opposite->price >= price;
  }

  // Searches only live orders in the ID's collision chain.
  [[nodiscard]] Order *find_active_order(core::OrderId order_id) noexcept {
    Order *order = orders_[order_id % OrderCapacity];
    while (order && order->id != order_id) {
      order = order->hash_next;
    }
    return order;
  }

  // Distinguishes closed ID space from IDs beyond the accepted high-water mark.
  [[nodiscard]] ReasonCode
  lookup_reject_reason(core::OrderId order_id) const noexcept {
    return order_id <= last_order_id_ ? ReasonCode::ORDER_NOT_ACTIVE
                                     : ReasonCode::ORDER_NOT_FOUND;
  }

  // Checks order fields and the strictly increasing per-book exchange ID.
  [[nodiscard]] std::optional<ReasonCode>
  validate_new_order(core::OrderId order_id, core::Side side, core::Price price,
                     core::Quantity qty, core::OrderType order_type,
                     core::Price trigger_price,
                     core::Quantity display_qty) const noexcept {
    if (qty == 0) {
      return ReasonCode::ZERO_QUANTITY;
    }

    if (order_id <= last_order_id_) {
      return ReasonCode::DUPLICATE_ORDER_ID;
    }
    if ((side != Side::BUY && side != Side::SELL) ||
        order_type > OrderType::POST_ONLY) {
      return ReasonCode::INVALID_ORDER;
    }
    if (price < 0 || (price == 0 && order_type != OrderType::MARKET &&
                      order_type != OrderType::STOP)) {
      return ReasonCode::NEGATIVE_PRICE;
    }

    if ((order_type == core::OrderType::STOP ||
         order_type == core::OrderType::STOP_LIMIT) &&
        trigger_price <= 0) {
      return ReasonCode::NEGATIVE_PRICE;
    }

    if (order_type == core::OrderType::ICEBERG &&
        (display_qty == 0 || display_qty > qty)) {
      return ReasonCode::INVALID_ICEBERG_DISPLAY;
    }

    if (order_type == core::OrderType::MARKET &&
        opposite_best_level(side) == nullptr) {
      return ReasonCode::BOOK_EMPTY;
    }

    return std::nullopt;
  }

  // Locates a price or its insertion point in a worst-to-best index.
  static Levels::iterator price_position(Levels &levels, Side side, Price price) {
    if (side == Side::BUY) {
      return std::ranges::lower_bound(levels, price, std::less{}, &Level::price);
    }
    return std::ranges::lower_bound(levels, price, std::greater{}, &Level::price);
  }

  // Counts the initial FIFO prefix and all possible refreshed peaks at a price.
  static std::uint64_t level_event_bound(const Level &level,
                                         Quantity &remaining) noexcept {
    const Quantity incoming = remaining;
    Quantity visible_needed = incoming;
    std::uint64_t slices = 0;
    std::uint64_t refreshes = 0;
    for (auto *order = level.head; order && visible_needed; order = order->next) {
      visible_needed -= std::min(visible_needed, order->display_qty);
      remaining -= std::min(remaining, order->qty);
      ++slices;
      if (order->hidden_qty) {
        refreshes += 1 + (order->hidden_qty - 1) / order->peak_qty;
      }
    }
    const auto fills = std::min<std::uint64_t>(incoming, slices + refreshes);
    return 2 * fills + std::min(fills, refreshes);
  }

  // Reserves a trade, passive fill and refresh per unit plus two final reports.
  bool reserve_cascade(std::uint64_t &needed, std::size_t &levels_needed) const {
    for (const auto *stops : {&stop_buys_, &stop_sells_}) {
      for (const Order *stop : *stops) {
        const auto bound = 3ULL * stop->qty + 2;
        if (bound > EventCapacity - needed) {
          return false;
        }
        needed += bound;
        if (stop->type == OrderType::STOP_LIMIT) {
          ++levels_needed;
        }
      }
    }
    return true;
  }

  // Bounds fills and refreshes before any price, quantity or FIFO link changes.
  std::optional<ReasonCode> preflight(Side side, Price price, Quantity qty,
                                      OrderType type, const Order *old = nullptr) {
    if (type == OrderType::STOP || type == OrderType::STOP_LIMIT) {
      if (stop_buys_.size() + stop_sells_.size() >= StopCapacity) {
        return ReasonCode::STOP_CAPACITY_EXCEEDED;
      }
      return std::nullopt;
    }
    if (type == OrderType::POST_ONLY && would_cross(side, price)) {
      return ReasonCode::POST_ONLY_WOULD_CROSS;
    }

    const auto &opposite = side == Side::BUY ? asks_ : bids_;
    std::size_t levels_needed = level_count();
    if (old && old->parent_level->order_count == 1) {
      --levels_needed;
    }
    std::uint64_t needed = old ? 2 : 1;
    Quantity remaining = qty;
    bool cascade = false;
    for (auto it = opposite.rbegin(); it != opposite.rend() && remaining; ++it) {
      const Level &level = **it;
      if (!is_marketable(side, type, price, level.price)) {
        break;
      }
      cascade |= can_trigger(level.price);
      needed += level_event_bound(level, remaining);
      if (remaining) {
        --levels_needed;
      }
    }
    if (type == OrderType::FOK && remaining) {
      return ReasonCode::FOK_INSUFFICIENT_LIQUIDITY;
    }
    if (remaining < qty) {
      ++needed;
    }
    if (remaining) {
      ++needed;
      if (allows_resting(type)) {
        auto &own = side == Side::BUY ? bids_ : asks_;
        auto pos = price_position(own, side, price);
        if (pos == own.end() || (*pos)->price != price ||
            (old && old->parent_level == *pos && (*pos)->order_count == 1)) {
          ++levels_needed;
        }
      }
    }
    if (needed > EventCapacity ||
        (cascade && !reserve_cascade(needed, levels_needed))) {
      return ReasonCode::EVENT_CAPACITY_EXCEEDED;
    }
    if (levels_needed > LevelCapacity) {
      return ReasonCode::LEVEL_POOL_EXHAUSTED;
    }
    return std::nullopt;
  }

  void replenish_iceberg(Order &order, core::Timestamp event_timestamp) {
    Level *level = order.parent_level;
    if (level == nullptr) {
      return;
    }

    level->remove_order(&order);
    order.timestamp = event_timestamp;
    const core::Quantity replenished =
        std::min(order.hidden_qty, order.peak_qty);
    order.hidden_qty -= replenished;
    order.display_qty = replenished;
    level->add_order(&order);
    emit_rested(event_timestamp, order);
  }

  // Matches in FIFO order until the aggressor fills or the level is recycled.
  void match_fifo_at_level(Order &aggressor, Level &level,
                           core::Timestamp event_timestamp,
                           core::Price &last_fill_price) {
    while (aggressor.qty > 0 && !level.is_empty()) {
      Order *passive = level.front();
      if (passive == nullptr) {
        break;
      }

      if (passive->display_qty == 0) {
        if (passive->hidden_qty > 0) {
          replenish_iceberg(*passive, event_timestamp);
          continue;
        }
        break;
      }

      const core::Quantity trade_qty =
          std::min(aggressor.qty, passive->display_qty);
      const bool removes_level =
          level.order_count == 1 && trade_qty == passive->qty;
      execute_trade_slice(aggressor, *passive, trade_qty, event_timestamp,
                          last_fill_price);
      if (removes_level) {
        return;
      }
    }
  }

  // Appends the order to its price FIFO using a reserved level if necessary.
  void insert_order(Order *order) {
    auto &own = order->side == Side::BUY ? bids_ : asks_;
    auto pos = price_position(own, order->side, order->price);
    if (pos == own.end() || (*pos)->price != order->price) {
      Level *level = std::construct_at(level_pool_.allocate());
      level->price = order->price;
      pos = own.insert(pos, level);
    }
    (*pos)->add_order(order);
  }

  // Removes a resting order and recycles its level if the FIFO becomes empty.
  void unlink_order(Order &order) noexcept {
    Level *level = order.parent_level;
    level->remove_order(&order);
    if (level->is_empty()) {
      auto &own = order.side == Side::BUY ? bids_ : asks_;
      own.erase(price_position(own, order.side, level->price));
      level_pool_.deallocate(level);
    }
  }

  // Removes all live references before returning the order slot.
  void retire_order(Order &order) noexcept {
    if (order.parent_level) {
      unlink_order(order);
    } else if (order.is_stop_order()) {
      auto &stops = order.side == Side::BUY ? stop_buys_ : stop_sells_;
      std::erase(stops, &order);
    }
    Order **link = &orders_[order.id % OrderCapacity];
    while (*link != &order) {
      link = &(*link)->hash_next;
    }
    *link = order.hash_next;
    order_pool_.deallocate(&order);
  }

  // Executes at the resting price and records stops touched by this print.
  void execute_trade_slice(Order &aggressor, Order &passive,
                           core::Quantity trade_qty,
                           core::Timestamp event_timestamp,
                           core::Price &last_fill_price) {
    const core::Price trade_price = passive.price;
    last_fill_price = trade_price;
    collect_stops(trade_price);

    aggressor.qty -= trade_qty;
    passive.qty -= trade_qty;
    passive.display_qty -= trade_qty;
    passive.parent_level->total_qty -= trade_qty;

    emit_trade(event_timestamp, aggressor, passive, trade_price, trade_qty);
    emit_passive_fill_state(event_timestamp, passive, trade_qty, trade_price);

    if (passive.qty == 0) {
      retire_order(passive);
    } else if (passive.display_qty == 0 && passive.hidden_qty > 0) {
      replenish_iceberg(passive, event_timestamp);
    } else {
      passive.status = core::OrderStatus::PARTIALLY_FILLED;
    }
  }

  // Applies the same crossing rule during preflight and execution.
  [[nodiscard]] static bool is_marketable(Side side, OrderType type, Price price,
                                          core::Price resting_price) noexcept {
    if (type == core::OrderType::MARKET) {
      return true;
    }

    if (side == core::Side::BUY) {
      return price >= resting_price;
    }
    return price <= resting_price;
  }

  // Detects whether a print can start a stop cascade.
  bool can_trigger(Price price) const noexcept {
    return (!stop_buys_.empty() && stop_buys_.back()->trigger_price <= price) ||
           (!stop_sells_.empty() && stop_sells_.back()->trigger_price >= price);
  }

  // Queues eligible buys then sells in trigger-price and arrival order.
  void collect_stops(Price price) {
    while (!stop_buys_.empty() && stop_buys_.back()->trigger_price <= price) {
      triggered_.push_back(stop_buys_.back());
      stop_buys_.pop_back();
    }
    while (!stop_sells_.empty() && stop_sells_.back()->trigger_price >= price) {
      triggered_.push_back(stop_sells_.back());
      stop_sells_.pop_back();
    }
  }

  // Completes each aggressor before draining its triggered orders iteratively.
  void execute_command(Order &order, Timestamp timestamp) {
    execute_inbound_order(order, timestamp, true);
    for (std::size_t i = 0; i < triggered_.size(); ++i) {
      activate_stop_order(*triggered_[i], timestamp);
    }
    triggered_.clear();
  }

  void activate_stop_order(Order &order, core::Timestamp event_timestamp) {
    order.timestamp = event_timestamp;
    if (order.type == core::OrderType::STOP) {
      order.type = core::OrderType::MARKET;
      order.price = 0;
    } else {
      order.type = core::OrderType::LIMIT;
    }

    execute_inbound_order(order, event_timestamp, false);
  }

  // Takes the best marketable level until the order fills or reaches its limit.
  void match(Order &aggressor, core::Timestamp event_timestamp,
             core::Price &last_fill_price) {
    auto &opposite = aggressor.side == Side::BUY ? asks_ : bids_;
    while (aggressor.qty && !opposite.empty()) {
      Level *level = opposite.back();
      if (!is_marketable(aggressor.side, aggressor.type, aggressor.price,
                         level->price)) {
        break;
      }
      match_fifo_at_level(aggressor, *level, event_timestamp, last_fill_price);
    }
  }

  // Parks stops or matches an aggressor and resolves its residual quantity.
  void execute_inbound_order(Order &order, core::Timestamp event_timestamp,
                             bool emit_accept_event) {
    if (emit_accept_event) {
      order.status = core::OrderStatus::ACCEPTED;
      emit_accepted(event_timestamp, order);
    }

    if (order.is_stop_order()) {
      park_stop_order(order);
      return;
    }

    const core::Quantity original_qty = order.qty;
    core::Price last_fill_price = 0;
    match(order, event_timestamp, last_fill_price);

    const core::Quantity total_filled = original_qty - order.qty;
    if (total_filled > 0) {
      emit_aggressor_fill_state(event_timestamp, order, total_filled,
                                last_fill_price);
    }

    if (order.qty == 0) {
      retire_order(order);
      return;
    }

    if (allows_resting(order.type)) {
      prepare_visible_slice(order);
      insert_order(&order);
      emit_rested(event_timestamp, order);
      order.status = total_filled > 0 ? core::OrderStatus::PARTIALLY_FILLED
                                      : core::OrderStatus::ACCEPTED;
      return;
    }

    emit_canceled(event_timestamp, order.id, order.qty);
    retire_order(order);
  }

  void prepare_visible_slice(Order &order) noexcept {
    if (order.type != core::OrderType::ICEBERG) {
      order.display_qty = order.qty;
      order.hidden_qty = 0;
      return;
    }

    order.display_qty = std::min(order.qty, order.peak_qty);
    order.hidden_qty = order.qty - order.display_qty;
  }

  // Places newer equal-price stops before older ones for FIFO removal at the back.
  void park_stop_order(Order &order) {
    if (order.side == Side::BUY) {
      auto pos = std::ranges::lower_bound(stop_buys_, order.trigger_price,
                                          std::greater{}, &Order::trigger_price);
      stop_buys_.insert(pos, &order);
    } else {
      auto pos = std::ranges::lower_bound(stop_sells_, order.trigger_price,
                                          std::less{}, &Order::trigger_price);
      stop_sells_.insert(pos, &order);
    }
  }

  // Reduces hidden quantity first without moving the order in its FIFO.
  void reduce_order_quantity(Order &order, core::Quantity new_qty,
                             core::Timestamp event_timestamp) {
    const core::Quantity old_display_qty = order.display_qty;
    const core::Quantity reduction = order.qty - new_qty;
    order.qty = new_qty;

    if (order.type == core::OrderType::ICEBERG) {
      core::Quantity remaining_reduction = reduction;
      const core::Quantity hidden_reduction =
          std::min(remaining_reduction, order.hidden_qty);
      order.hidden_qty -= hidden_reduction;
      remaining_reduction -= hidden_reduction;

      if (remaining_reduction > 0) {
        order.display_qty -= remaining_reduction;
        if (order.parent_level != nullptr) {
          order.parent_level->total_qty -= remaining_reduction;
        }
      }
    } else {
      order.display_qty = new_qty;
      if (order.parent_level != nullptr) {
        order.parent_level->total_qty -= reduction;
      }
    }

    if (order.parent_level != nullptr && order.display_qty != old_display_qty) {
      emit_reduced(event_timestamp, order.id, order.display_qty);
    }
  }

  // Writes one event into the batch reserved by preflight.
  void push_event(const Event &event) noexcept {
    event_storage_[event_count_++] = event;
  }

  void emit_reduced(core::Timestamp timestamp, core::OrderId order_id,
                    core::Quantity new_qty) {
    push_event(Event::make(OrderReduced{
        .sequence_number = next_sequence(),
        .timestamp = timestamp,
        .order_id = order_id,
        .new_qty = new_qty,
    }));
  }

  void emit_rested(core::Timestamp timestamp, const Order &order) {
    push_event(Event::make(OrderRested{
        .sequence_number = next_sequence(),
        .timestamp = timestamp,
        .order_id = order.id,
        .symbol = symbol_,
        .side = order.side,
        .price = order.price,
        .qty = order.display_qty,
    }));
  }

  void emit_trade(core::Timestamp timestamp, const Order &aggressor,
                  const Order &passive, core::Price price, core::Quantity qty) {
    const core::OrderId buy_order_id =
        aggressor.side == core::Side::BUY ? aggressor.id : passive.id;
    const core::OrderId sell_order_id =
        aggressor.side == core::Side::SELL ? aggressor.id : passive.id;

    push_event(Event::make(Trade{
        .sequence_number = next_sequence(),
        .timestamp = timestamp,
        .match_id = next_match_id_++,
        .symbol = symbol_,
        .buy_order_id = buy_order_id,
        .sell_order_id = sell_order_id,
        .price = price,
        .qty = qty,
    }));
  }

  void emit_passive_fill_state(core::Timestamp timestamp, const Order &passive,
                               core::Quantity filled_qty, core::Price price) {
    if (passive.qty == 0) {
      push_event(Event::make(OrderFilled{
          .sequence_number = next_sequence(), // TODO: ADD Sequence number when
                                              // Sequencer is added!
          .timestamp = timestamp,
          .order_id = passive.id,
          .filled_qty = filled_qty,
          .price = price,
      }));
      return;
    }

    push_event(Event::make(OrderPartiallyFilled{
        .sequence_number = next_sequence(), // TODO: ADD Sequence number when
                                            // Sequencer is added!
        .timestamp = timestamp,
        .order_id = passive.id,
        .filled_qty = filled_qty,
        .remaining_qty = passive.qty,
        .price = price,
    }));
  }

  void emit_canceled(core::Timestamp timestamp, core::OrderId order_id,
                     core::Quantity canceled_qty) {
    push_event(Event::make(OrderCanceled{
        .sequence_number = next_sequence(),
        .timestamp = timestamp,
        .order_id = order_id,
        .canceled_qty = canceled_qty,
    }));
  }

  void emit_accepted(core::Timestamp timestamp, const Order &order) {
    push_event(Event::make(OrderAccepted{
        .sequence_number = next_sequence(), // TODO: ADD Sequence number when
                                            // Sequencer is added!
        .timestamp = timestamp,
        .order_id = order.id,
        .symbol = symbol_,
        .side = order.side,
        .price = order.type == core::OrderType::STOP ? order.trigger_price
                                                     : order.price,
        .qty = order.qty,
        .order_type = order.type,
    }));
  }

  void emit_aggressor_fill_state(core::Timestamp timestamp,
                                 const Order &aggressor,
                                 core::Quantity total_filled,
                                 core::Price last_fill_price) {
    if (aggressor.qty == 0) {
      push_event(Event::make(OrderFilled{
          .sequence_number = next_sequence(),
          .timestamp = timestamp,
          .order_id = aggressor.id,
          .filled_qty = total_filled,
          .price = last_fill_price,
      }));
      return;
    }

    push_event(Event::make(OrderPartiallyFilled{
        .sequence_number = next_sequence(),
        .timestamp = timestamp,
        .order_id = aggressor.id,
        .filled_qty = total_filled,
        .remaining_qty = aggressor.qty,
        .price = last_fill_price,
    }));
  }

  void emit_rejected(core::Timestamp timestamp, core::OrderId order_id,
                     ReasonCode reason) {
    push_event(Event::make(OrderRejected{
        .sequence_number = next_sequence(), // TODO: ADD Sequence number when
                                            // Sequencer is added!
        .timestamp = timestamp,
        .order_id = order_id,
        .reason_code = reason,
    }));
  }

  core::Symbol symbol_{};
  core::SequenceNumber local_sequence_{0};
  core::SequenceNumber &event_sequence_;

  Levels bids_;
  Levels asks_;
  Stops stop_buys_;
  Stops stop_sells_;
  Stops triggered_;
  std::unique_ptr<Order *[]> orders_;
  OrderId last_order_id_{0};

  core::MemoryPool<Order, OrderCapacity> order_pool_{};
  core::MemoryPool<Level, LevelCapacity> level_pool_{};

  std::unique_ptr<Event[]> event_storage_;
  std::size_t event_count_{0};

  core::MatchId next_match_id_{1};
};

} // namespace exchange::matching
