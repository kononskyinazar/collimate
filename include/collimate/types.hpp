#pragma once
#include <cstdint>

namespace collimate {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

// The decoder is the only place a wire side byte is interpreted; everything
// downstream sees this enum and may use it as an index.
enum class Side : u8 { Bid = 0, Ask = 1 };

}  // namespace collimate
