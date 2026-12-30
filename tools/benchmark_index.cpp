#include "core/DatabaseRuntime.hpp"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <bit>
#include <stdexcept>

using namespace zenthrildb;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv) {
  if ((argc != 2 && argc != 3) || std::filesystem::exists(argv[1])) return 2;
  const std::filesystem::path path(argv[1]);
  const int count = argc == 3 ? std::stoi(argv[2]) : 256;
  if (count < 4 || count > 2048 || !std::has_single_bit(static_cast<unsigned>(count))) return 2;
  const auto size = argc == 3 ? 4096 : 64;
  const std::vector<Byte> value(size, 42);
  const std::vector<Byte> updated(size, 43);
  const auto key = [count](int i) { return "key-" + std::to_string((i * 137) % count); };
  auto start = Clock::now();
  auto report = [&] {
    const auto now = Clock::now();
    std::cout << std::chrono::duration<double, std::milli>(now - start).count() << ',';
    start = now;
  };
  {
    DatabaseRuntime db(path, true);
    (void)db.createTable("records");
    if (!db.records().enableCompactIndex("records")) throw std::runtime_error("Expected empty table");
    auto& records = db.records();
    start = Clock::now();
    for (int i = 0; i < count; ++i) records.put("records", key(i), value);
    report();
    for (int i = 0; i < 4 * count; ++i)
      if (records.get("records", key(i)) != value) throw std::runtime_error("get mismatch");
    report();
    for (int i = 0; i < count / 4; ++i) {
      records.put("records", key(i), updated);
      if (records.get("records", key(i)) != updated) throw std::runtime_error("update mismatch");
    }
    report();
    for (int i = 0; i < count / 4; ++i)
      if (!records.erase("records", key(i))) throw std::runtime_error("erase mismatch");
    report();
  }
  start = Clock::now();
  {
    DatabaseRuntime reopened(path);
    report();
    for (int i = 0; i < count; ++i) {
      auto result = reopened.records().get("records", key(i));
      if (i < count / 4 ? result.has_value() : result != value) throw std::runtime_error("reopen mismatch");
    }
  }
  if (argc == 3) {
    // Damage only the benchmark's new file. Page 4 is its first table root.
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    const auto offset = DatabaseHeader::serializedSize() + kFirstUserPageId * kDefaultPageSize + 32;
    file.seekg(offset);
    const char original = static_cast<char>(file.get());
    file.seekp(offset);
    file.put(static_cast<char>(original ^ 1));
    file.close();
    start = Clock::now();
    DatabaseRuntime repaired(path);
    report();
    if (repaired.records().scan("records").size() != static_cast<std::size_t>(count * 3 / 4))
      throw std::runtime_error("repair mismatch");
  }
  auto wal = path;
  wal.replace_extension(".wal");
  std::cout << std::filesystem::file_size(path) << ',' << std::filesystem::file_size(wal) << '\n';
}
