#pragma once
#include <vector>
#include <cstdint>
namespace DbServerError {
inline int Parse(const std::vector<std::uint8_t>& packet){return packet.size()>=3 && packet[0]==0xff ? static_cast<int>(packet[1])|(static_cast<int>(packet[2])<<8) : 0;}
}
