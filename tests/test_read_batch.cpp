#include "core/DatabaseRuntime.hpp"
#include "tests/TestDatabaseFiles.hpp"
#include <array>
#include <chrono>
#include <future>
#include <stdexcept>

using namespace zenthrildb;

int main() {
  const auto dir = std::filesystem::temp_directory_path() /
    ("zdb_batch_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  if (!std::filesystem::create_directory(dir)) throw std::runtime_error("temp directory");
  const auto path = dir / "batch.zdb";
  {
    DatabaseRuntime db(path, true);
    (void)db.createTable("t");
    auto& records = db.records();
    records.put("t", "k", std::vector<Byte>{0});
    records.put("t", "empty", {});
    std::vector<std::string_view> keys(256, "k");
    keys[1] = "missing";
    keys[2] = "empty";
    auto writer = std::async(std::launch::async, [&] {
      for (Byte i = 1; i <= 16; ++i) records.put("t", "k", std::vector<Byte>{i});
    });
    for (int pass = 0; pass < 16; ++pass) {
      const auto values = records.getMany("t", keys);
      if (values.size() != keys.size() || !values[0] || values[1] ||
          !values[2] || !values[2]->empty()) throw std::runtime_error("batch positions");
      for (std::size_t i = 3; i < values.size(); ++i)
        if (values[i] != values[0]) throw std::runtime_error("mixed versions");
    }
    writer.get();
    keys.push_back("k");
    try {
      (void)records.getMany("t", keys);
      throw std::runtime_error("batch limit");
    } catch (const std::length_error&) {}
  }
  {
    DatabaseRuntime db(path);
    const std::array<std::string_view, 1> keys{"k"};
    if (db.records().getMany("t", keys).at(0) != std::vector<Byte>{16})
      throw std::runtime_error("reopen");
    (void)db.checkConsistency();
  }
  removeTestDatabaseArtifacts(path);
  std::filesystem::remove(dir);
}
