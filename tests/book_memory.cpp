#include "matching/matching_engine.h"

#include <cstdio>
#include <cstdlib>
#include <new>

#include "check.h"

using namespace exchange::matching;

static std::size_t allocations = 0;
static std::size_t requested = 0;

// Counts requested bytes for ordinary and over-aligned allocations in this probe.
static void *allocate(std::size_t bytes, std::size_t alignment) {
  void *ptr = nullptr;
  check(::posix_memalign(&ptr, alignment, bytes ? bytes : 1) == 0);
  ++allocations;
  requested += bytes;
  return ptr;
}

// Measures ordinary allocations from the book and its indexes.
void *operator new(std::size_t bytes) {
  return allocate(bytes, alignof(std::max_align_t));
}

// Measures over-aligned pool storage.
void *operator new(std::size_t bytes, std::align_val_t align) {
  return allocate(bytes, static_cast<std::size_t>(align));
}

// Releases ordinary storage.
void operator delete(void *ptr) noexcept { std::free(ptr); }

// Releases ordinary storage when its size is known.
void operator delete(void *ptr, std::size_t) noexcept { std::free(ptr); }

// Releases aligned storage.
void operator delete(void *ptr, std::align_val_t) noexcept { std::free(ptr); }

// Releases aligned storage when its size is known.
void operator delete(void *ptr, std::size_t, std::align_val_t) noexcept {
  std::free(ptr);
}

// Reconciles measured startup storage and checks for allocations after warmup.
template <BookCapacities limits> static void measure(const char *name) {
  using Book = OrderBook<limits.orders, limits.levels, limits.events, limits.stops>;
  using Engine = MatchingEngine<limits.orders, limits.levels, limits.events,
                                limits.stops>;
  constexpr auto symbol = exchange::core::make_symbol("ABC");
  Engine engine;
  const auto before = requested;
  engine.prepare_symbols({&symbol, 1});
  const auto startup = requested - before;
  const auto bytes = engine.find_book(symbol)->storage_bytes();
  check(startup > bytes);
  InboundOrder order{.symbol = symbol, .price = 100, .qty = 3};
  for (OrderId id = 1; id <= 10'001; ++id) {
    if (id == 2) {
      allocations = 0;
    }
    order.order_id = 4 * id;
    order.timestamp = id;
    order.price = id;
    order.side = Side::BUY;
    order.order_type = OrderType::LIMIT;
    order.action = RequestAction::ADD;
    check(engine.process_order(order).size() == 2);
    order.action = RequestAction::MODIFY;
    order.price += 1;
    check(engine.process_order(order).size() == 3);
    order.action = RequestAction::CANCEL;
    check(engine.process_order(order).size() == 1);
    order.action = RequestAction::ADD;
    ++order.order_id;
    order.order_type = OrderType::STOP;
    order.trigger_price = order.price;
    check(engine.process_order(order).size() == 1);
    ++order.order_id;
    order.order_type = OrderType::ICEBERG;
    order.display_qty = 1;
    order.side = Side::SELL;
    check(engine.process_order(order).size() == 2);
    ++order.order_id;
    order.order_type = OrderType::FOK;
    order.side = Side::BUY;
    check(engine.process_order(order).size() == 11);
  }
  const auto hot = allocations;
  std::printf("%s object=%zu order_slots=%zu level_slots=%zu buckets=%zu "
              "prices=%zu stops=%zu events=%zu book=%zu map_node=%zu "
              "per_symbol=%zu hot_allocations=%zu\n",
              name, sizeof(Book),
              exchange::core::MemoryPool<Order, limits.orders>::storage_bytes,
              exchange::core::MemoryPool<Level, limits.levels>::storage_bytes,
              limits.orders * sizeof(Order *), limits.levels * 2 * sizeof(Level *),
              limits.stops * 3 * sizeof(Order *), limits.events * sizeof(Event),
              bytes, startup - bytes, startup, hot);
  check(hot == 0);
}

// Measures one prepared symbol at a time for both capacity profiles.
int main() {
  measure<development>("development");
  measure<benchmark>("benchmark");
}
