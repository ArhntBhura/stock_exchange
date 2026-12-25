#pragma once

#include <cstddef>
#include <memory>
#include <type_traits>

namespace exchange::core {

template <typename T, std::size_t N>
class MemoryPool {
  static_assert(N > 0, "MemoryPool capacity must be positive.");
  static_assert(sizeof(T) >= sizeof(void *),
                "Object storage must fit an intrusive free-list pointer.");

  static_assert(std::is_trivially_destructible_v<T>,
                "Live slots need no destruction when the pool is released.");

  struct FreeNode {
    FreeNode *next;
  };

  struct alignas((alignof(T) > 64U) ? alignof(T) : 64U) Slot {
    std::byte storage[sizeof(T)];
  };

public:
  static constexpr std::size_t storage_bytes = N * sizeof(Slot);

  MemoryPool() : slots_(std::make_unique<Slot[]>(N)) { initialize_free_list(); }

  MemoryPool(const MemoryPool &) = delete;
  MemoryPool &operator=(const MemoryPool &) = delete;
  MemoryPool(MemoryPool &&) = delete;
  MemoryPool &operator=(MemoryPool &&) = delete;

  // Reports the number of slots checked out by the owner.
  [[nodiscard]] std::size_t size() const noexcept { return allocated_count_; }

  // Ends the free link's lifetime and returns storage for construct_at.
  T *allocate() noexcept {
    if (free_list_head_ == nullptr) [[unlikely]] {
      return nullptr;
    }

    FreeNode *node = free_list_head_;
    free_list_head_ = free_list_head_->next;
    std::destroy_at(node);
    ++allocated_count_;
    return reinterpret_cast<T *>(node);
  }

  // Destroys a live object and constructs a free link in its slot.
  void deallocate(T *object) noexcept {
    if (object == nullptr) [[unlikely]] {
      return;
    }

    std::destroy_at(object);
    auto *node = reinterpret_cast<FreeNode *>(object);
    free_list_head_ = std::construct_at(node, FreeNode{free_list_head_});
    --allocated_count_;
  }

private:
  // Starts a free link's lifetime in each aligned slot.
  void initialize_free_list() noexcept {
    free_list_head_ = nullptr;
    for (std::size_t index = 0; index < N; ++index) {
      auto *node = reinterpret_cast<FreeNode *>(slots_[index].storage);
      free_list_head_ = std::construct_at(node, FreeNode{free_list_head_});
    }
  }

  std::unique_ptr<Slot[]> slots_;

  FreeNode *free_list_head_{nullptr};

  std::size_t allocated_count_{0};
};

} // namespace exchange::core
