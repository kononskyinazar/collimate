#pragma once
#include <cstdint>

namespace collimate {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

enum class Side : u8 { Bid = 0, Ask = 1 };

}  // namespace collimate
