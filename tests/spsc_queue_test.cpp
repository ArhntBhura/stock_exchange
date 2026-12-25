#include "core/spsc_queue.h"

#include <thread>

#include "check.h"

using Queue = exchange::core::SPSCQueue<unsigned, 8>;
constexpr unsigned messages = 100'000;

// Publishes consecutive values and retries when the consumer falls behind.
static void produce(Queue &queue) {
  for (unsigned i = 0; i < messages; ++i) {
    while (!queue.push(i)) {
      std::this_thread::yield();
    }
  }
}

// Checks all slots, repeated wraparound and FIFO publication across two threads.
int main() {
  Queue queue;
  unsigned value = 0;
  for (unsigned round = 0; round < 100; ++round) {
    check(queue.empty() && !queue.pop(value));
    for (unsigned i = 0; i < 8; ++i) {
      check(queue.push(i));
    }
    check(!queue.push(9));
    for (unsigned i = 0; i < 8; ++i) {
      check(queue.pop(value) && value == i);
    }
  }
  std::jthread producer(produce, std::ref(queue));
  for (unsigned i = 0; i < messages; ++i) {
    while (!queue.pop(value)) {
      std::this_thread::yield();
    }
    check(value == i);
  }
  producer.join();
  check(queue.empty());
}
