#pragma once
#include <cstdint>
namespace UiPlayerIdentity {
inline bool Matches(std::uint64_t expected, std::uint64_t observed) {
 return expected != 0 && observed != 0 && expected == observed;
}
}