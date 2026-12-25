# Stock Exchange

A C++20 project for learning how a stock exchange matches orders, manages
memory and handles network traffic on Linux.

**Current milestone: Stage 02 — matching and bounded storage.** The in-memory
engine can process orders for multiple symbols through its C++ API. The TCP
gateway works in isolation. Connecting clients to the engine and settling
trades are still ahead. The `exchange`, `trader_terminal` and `liquidity_bot`
executables currently print `Hello World`.

## What works today

| Component | Implementation and status |
| --- | --- |
| [Core](src/core/) | Fixed-point prices with four decimal places, logical timestamps, reusable memory pools and bounded single-producer/single-consumer queues. |
| [Matching engine](src/matching/matching_engine.h) | Routes add, modify and cancel commands to per-symbol books. Assigns event numbers across books and rejects unknown symbols after initialization. |
| [Order book](src/matching/order_book.h) | Matches by price and arrival order, supports partial fills and multi-level sweeps, and checks storage capacity before applying commands. |
| [Linux gateway](src/gateway/) | Implements a binary protocol, sessions, buffered writes and nonblocking TCP with `epoll`. Tests cover loopback traffic, backpressure and disconnects. |
| [Risk](src/risk/risk_gateway.h) | Defines rejection messages, reason codes and a queue. Account checks and trading limits are pending. |

### How matching works

The best price trades first. At the same price, the earliest order trades
first (FIFO). Trades execute at the resting order's price.

For example, a seller offers 7 shares at 12.0000. A buyer submits a limit
order for 9 shares at 12.0001. The engine trades 7 shares at 12.0000 and
leaves a bid for 2 shares at 12.0001. The
[matching engine test](tests/matching_engine_test.cpp) checks the event
sequence and then cancels the remaining bid.

| Order type | Behavior |
| --- | --- |
| Limit, Good Till Cancelled (GTC) | Trade within the price limit and rest any remainder. |
| Market | Sweep available liquidity and cancel any remainder. An empty opposite book causes rejection. |
| Immediate or Cancel (IOC) | Trade immediately within the limit and cancel the remainder. |
| Fill or Kill (FOK) | Fill the entire quantity within the limit or reject. Available liquidity includes hidden iceberg shares. |
| Post Only | Reject an order that would trade immediately. |
| Iceberg | Display one peak at a time. Each refreshed peak joins the back of its price queue. |
| Stop, Stop Limit | A qualifying trade activates a market or limit order. Cascades run iteratively. |

Reducing quantity at the same price preserves priority. Increasing quantity
or changing price loses priority. A rejected replacement leaves the original
order in place.

## Build and test

Target: Ubuntu 24.04 LTS on x86-64. Use GCC 13 or Clang 18, CMake 3.24 or
newer, Ninja and CTest. Run from the repository root:

```sh
cmake --preset debug
cmake --build --preset debug --parallel 4
ctest --preset debug --output-on-failure --no-tests=error
```

The build compiles each public header independently. The five [tests](tests/)
exercise the matching engine, order book, randomized order traces, queue and
gateway. Other [presets](CMakePresets.json) are `release`, `clang`, `asan`,
`tsan` and `bench`. Only `bench` enables `-march=native`.

## What has been verified

- GCC Debug, GCC Release and Clang Debug each passed all five tests.
- An [independent reference book](tests/book_churn_test.cpp) checked 60,000
  seeded actions against the engine, comparing trades, prices, quantities,
  FIFO links and pool counts after each action.
- AddressSanitizer and UndefinedBehaviorSanitizer passed the matching tests,
  including 4,000 storage reuse cycles and a chain of 1,024 stops.
- Clang ThreadSanitizer passed the two-thread queue test. GCC ThreadSanitizer
  encountered a memory-mapping error before the test started on the reference host.

### Memory per prepared symbol

The [memory probe](tests/book_memory.cpp) measured these C++ allocation
requests on Ubuntu x86-64 with GCC 13.3 in Release mode:

| Profile | Orders | Price levels | Events | Stops | Bytes per symbol |
| --- | ---: | ---: | ---: | ---: | ---: |
| Development | 100,000 | 4,096 | 32,768 | 4,096 | 16,385,560 |
| Benchmark | 1,000,000 | 16,384 | 262,144 | 65,536 | 157,758,232 |

Both profiles recorded **zero additional C++ allocations** over 10,000
order cycles after warmup. The totals include the book, pools, indexes,
event storage and engine map node. They exclude allocator overhead and
gateway resources. To reproduce the measurement:

```sh
cmake --preset release
cmake --build --preset release --target book_memory --parallel 4
./build/release/book_memory
```

## Remaining work

The planned server will give one writer responsibility for the following
sequence. It will settle each command before evaluating the next.

```text
Gateway → Risk checks → Command sequencing → Journal → Matching → Settlement
```

- **Risk and settlement:** track cash, positions, reservations and limits.
  Map client order IDs to the increasing exchange IDs required by each book.
- **Persistence and recovery:** journal commands, take snapshots and verify
  deterministic replay after restart.
- **Server integration:** connect the gateway and writer through bounded
  queues, preserve private reports under backpressure and handle shutdown.
- **Market data and clients:** publish trades and book updates from a separate
  public replica, then implement the trading terminal and liquidity bot.
- **Performance and reliability:** measure end-to-end throughput and tail
  latency, stress slow clients and validate capacity under sustained load.
  Sorted price indexes can require linear pointer moves, and conservative
  stop-cascade checks can reject commands that would fit in practice.
