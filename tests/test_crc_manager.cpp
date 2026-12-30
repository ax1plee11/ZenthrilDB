#include "core/CRCManager.hpp"

#include <array>
#include <cassert>

using namespace zenthrildb;

void test_crc32() {
  const std::array<Byte, 4> data{0x01, 0x02, 0x03, 0x04};
  constexpr std::array<Byte, 9> reference{'1','2','3','4','5','6','7','8','9'};
  assert(CRCManager::compute(reference) == 0xCBF43926u);
  assert(CRCManager::compute({}) == 0);
  const auto crc = CRCManager::compute(data);
  assert(CRCManager::verify(data, crc));
}
