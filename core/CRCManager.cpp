#include "core/CRCManager.hpp"

#include <array>

namespace zenthrildb {
namespace {

// Reflected IEEE CRC-32. Each successive table advances a byte by eight bits.
constexpr auto tables = [] {
  std::array<std::array<std::uint32_t, 256>, 8> result{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    auto crc = i;
    for (int bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    result[0][i] = crc;
  }
  for (std::uint32_t i = 0; i < 256; ++i) {
    auto crc = result[0][i];
    for (std::size_t n = 1; n < result.size(); ++n) {
      crc = (crc >> 8) ^ result[0][crc & 255u];
      result[n][i] = crc;
    }
  }
  return result;
}();

} // namespace

std::uint32_t CRCManager::compute(std::span<const Byte> bytes) noexcept {
  std::uint32_t crc = 0xFFFFFFFFu;
  const auto* data = bytes.data();
  auto remaining = bytes.size();
  while (remaining >= 8) {
    crc = tables[7][(crc ^ data[0]) & 255u] ^
          tables[6][((crc >> 8) ^ data[1]) & 255u] ^
          tables[5][((crc >> 16) ^ data[2]) & 255u] ^
          tables[4][(crc >> 24) ^ data[3]] ^
          tables[3][data[4]] ^ tables[2][data[5]] ^ tables[1][data[6]] ^ tables[0][data[7]];
    data += 8;
    remaining -= 8;
  }
  for (std::size_t i = 0; i < remaining; ++i)
    crc = (crc >> 8) ^ tables[0][(crc ^ data[i]) & 255u];
  return ~crc;
}

bool CRCManager::verify(std::span<const Byte> bytes, std::uint32_t expectedChecksum) noexcept {
  return compute(bytes) == expectedChecksum;
}

} // namespace zenthrildb
