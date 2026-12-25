#pragma once

#include <cstdint>

#include "core/spsc_queue.h"
#include "matching/matching_engine.h"

namespace exchange::risk {

enum class RiskRejectReason : std::uint16_t {
  INSUFFICIENT_CASH = 1,
  INSUFFICIENT_POSITION = 2,
  ORDER_LIMIT_EXCEEDED = 3,
};

struct RejectedOrder {
  matching::InboundOrder order;
  RiskRejectReason reason;
};

using RiskRejectQueue = core::SPSCQueue<RejectedOrder, 16'384>;

} // namespace exchange::risk
