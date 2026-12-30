#include "core/DatabaseRuntime.hpp"
#include "tests/IndependentStorageInspector.hpp"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

using namespace zenthrildb;

namespace {
using stage8::Bytes;
constexpr std::size_t kHeader = 48, kPage = 8192;

void writeBytes(const std::filesystem::path& path, const Bytes& bytes) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  output.close();
  if (!output) throw std::runtime_error("Cannot write independent metadata fixture");
}
void setNumber(Bytes& bytes, std::size_t offset, std::uint64_t value, std::size_t width = 4) {
  assert(offset <= bytes.size() && width <= bytes.size() - offset);
  for (std::size_t i = 0; i < width; ++i) bytes[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
}
std::size_t pageOffset(std::uint32_t id) { return kHeader + std::size_t{id} * kPage; }
void fixPageCrc(Bytes& data, std::uint32_t id) {
  const auto offset = pageOffset(id);
  const auto crc = stage8::independent::crc(std::span<const std::uint8_t>(data).subspan(offset, kPage), 8, 4);
  setNumber(data, offset + 8, crc);
}
std::filesystem::path walPath(std::filesystem::path path) { path.replace_extension(".wal"); return path; }

struct TemporaryDirectory {
  std::filesystem::path path = std::filesystem::temp_directory_path() /
    ("zenthrildb-stage8-integrity-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  TemporaryDirectory() { if (!std::filesystem::create_directory(path)) throw std::runtime_error("Cannot create integrity test directory"); }
  ~TemporaryDirectory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};

void exerciseIndependentRejection(const std::filesystem::path& source, const std::filesystem::path& directory,
                                  std::uint32_t root) {
  const auto valid = stage8::inspect(source);
  assert(valid.freeIds.size() >= 2 && valid.tables.at("keep").size() == 3);
  const auto sourceData = stage8::independent::read(source);
  const auto sourceWal = stage8::independent::read(walPath(source));
  const auto firstRecord = static_cast<std::uint32_t>(stage8::independent::number(sourceData, pageOffset(root) + 24));
  assert(firstRecord >= 4);
  std::size_t cases = 0;
  const auto reject = [&](const char* name, const std::function<void(Bytes&, Bytes&)>& corrupt) {
    auto data = sourceData, wal = sourceWal;
    corrupt(data, wal);
    const auto fixture = directory / (std::string(name) + ".zdb");
    writeBytes(fixture, data); writeBytes(walPath(fixture), wal);
    bool rejected = false;
    try { (void)stage8::inspect(fixture); }
    catch (const std::exception&) { rejected = true; }
    assert(rejected);
    // The independent validator must never normalize or repair rejected input.
    assert(stage8::independent::read(fixture) == data);
    assert(stage8::independent::read(walPath(fixture)) == wal);
    ++cases;
  };
  reject("page-crc", [&](auto& data, auto&) { data.at(pageOffset(firstRecord) + 200) ^= 1; });
  reject("duplicate-index-reference", [&](auto& data, auto&) {
    const auto first = stage8::independent::number(data, pageOffset(root) + 28);
    setNumber(data, pageOffset(root) + 32, first);
    fixPageCrc(data, root);
  });
  reject("free-occupied", [&](auto& data, auto&) {
    setNumber(data, pageOffset(3) + 28, root); fixPageCrc(data, 3);
  });
  reject("free-duplicate", [&](auto& data, auto&) {
    const auto id = stage8::independent::number(data, pageOffset(3) + 28);
    setNumber(data, pageOffset(3) + 32, id); fixPageCrc(data, 3);
  });
  reject("free-out-of-range", [&](auto& data, auto&) {
    setNumber(data, pageOffset(3) + 28, valid.totalPages); fixPageCrc(data, 3);
  });
  reject("free-reserved", [&](auto& data, auto&) {
    setNumber(data, pageOffset(3) + 28, 1); fixPageCrc(data, 3);
  });
  reject("future-page-lsn", [&](auto& data, auto&) {
    setNumber(data, pageOffset(firstRecord) + 8184, std::numeric_limits<std::uint64_t>::max(), 8);
    fixPageCrc(data, firstRecord);
  });
  reject("record-cycle", [&](auto& data, auto&) {
    setNumber(data, pageOffset(firstRecord) + 24, firstRecord); fixPageCrc(data, firstRecord);
  });
  reject("unreachable-record", [&](auto& data, auto&) {
    setNumber(data, pageOffset(root) + 24, 0); fixPageCrc(data, root);
  });
  reject("directory-orphan", [&](auto& data, auto&) {
    const auto count = stage8::independent::number(data, pageOffset(2) + 24);
    bool found = false;
    for (std::size_t index = 0; index < count; ++index) {
      const auto entry = pageOffset(2) + 28 + 88 * index;
      if (stage8::independent::number(data, entry) != firstRecord) continue;
      // CRC-valid owner mismatch leaves an allocated record outside its table.
      setNumber(data, entry + 20, 1); data.at(entry + 24) = 'x'; found = true; break;
    }
    assert(found); fixPageCrc(data, 2);
  });
  reject("wal-crc", [&](auto&, auto& wal) { wal.back() ^= 1; });
  reject("wal-truncated", [&](auto&, auto& wal) { wal.pop_back(); });
  reject("wal-generation", [&](auto&, auto& wal) {
    wal.at(12) ^= 1;
    setNumber(wal, 56, stage8::independent::crc(std::span<const std::uint8_t>(wal).first(56)));
  });
  assert(cases == 13);
  assert(stage8::independent::read(source) == sourceData);
  assert(stage8::independent::read(walPath(source)) == sourceWal);
  assert(stage8::inspect(source) == valid);
  std::cout << "Metadata integrity: 12 independent corruptions rejected without changing files\n";
}

void exerciseLifecycle(const std::filesystem::path& source, const std::filesystem::path& directory) {
  const auto beforeReuse = stage8::inspect(source);
  {
    DatabaseRuntime db(source);
    (void)db.createTable("reused");
    db.records().put("reused", "first", std::vector<Byte>{7, 0, 255});
    db.records().put("reused", "second", std::vector<Byte>{9});
    const auto erased = db.records().erase("reused", "second"); assert(erased);
    (void)db.checkConsistency();
    (void)db.checkpoint();
  }
  const auto expected = stage8::inspect(source);
  assert(expected.totalPages == beforeReuse.totalPages);
  assert(expected.freeIds.size() == 1);
  for (const auto id : beforeReuse.freeIds) {
    assert(expected.freeIds.contains(id) != expected.occupiedIds.contains(id));
  }
  assert(expected.tables.at("keep") == beforeReuse.tables.at("keep"));
  assert(expected.tables.at("reused").at("first") == (Bytes{7, 0, 255}));
  const auto sourceData = stage8::independent::read(source), sourceWal = stage8::independent::read(walPath(source));
  const auto snapshotDir = directory / "snapshot", reducedDir = directory / "reduced";
  DatabaseRuntime::snapshotTo(source, snapshotDir);
  const auto snapshot = snapshotDir / source.filename();
  (void)DatabaseRuntime::verifySnapshot(snapshot);
  assert(stage8::inspect(snapshot) == expected);
  DatabaseRuntime::reduceWalTo(source, reducedDir);
  const auto selected = reducedDir / source.filename();
  (void)DatabaseRuntime::verifySnapshot(selected);
  assert(stage8::inspect(selected) == expected);
  DatabaseRuntime::installReduction(source, selected);
  for (int iteration = 0; iteration != 2; ++iteration) {
    DatabaseRuntime db(source); // logical source must resolve to the installed pair
    assert(db.records().get("reused", "first") == (std::vector<Byte>{7, 0, 255}));
    assert(db.records().scan("keep").size() == 3);
    (void)db.checkConsistency();
  }
  // Inspect the physical selected pair; the oracle intentionally cannot resolve aliases.
  assert(stage8::inspect(selected) == expected);
  {
    DatabaseRuntime db(source);
    db.records().put("reused", "after-install", std::vector<Byte>{0, 8});
    (void)db.checkConsistency();
    (void)db.checkpoint();
  }
  const auto afterInstall = stage8::inspect(selected);
  assert(afterInstall.totalPages == expected.totalPages && afterInstall.freeIds.empty());
  assert(afterInstall.tables.at("reused").at("after-install") == (Bytes{0, 8}));
  assert(afterInstall.tables.at("keep") == expected.tables.at("keep"));
  const auto stableData = stage8::independent::read(selected), stableWal = stage8::independent::read(walPath(selected));
  {
    DatabaseRuntime db(source);
    assert(db.records().get("reused", "after-install") == (std::vector<Byte>{0, 8}));
    (void)db.checkConsistency();
  }
  assert(stage8::inspect(selected) == afterInstall);
  assert(stage8::independent::read(selected) == stableData && stage8::independent::read(walPath(selected)) == stableWal);
  assert(stage8::independent::read(source) == sourceData && stage8::independent::read(walPath(source)) == sourceWal);
  assert(stage8::inspect(snapshot) == expected);
  std::cout << "Metadata integrity: drop/reuse/checkpoint/snapshot/reduction/install/reopen invariants passed\n";
}
} // namespace

void test_metadata_integrity() {
  TemporaryDirectory directory;
  const auto source = directory.path / "metadata.zdb";
  std::uint32_t root = 0;
  {
    DatabaseRuntime db(source, true);
    root = db.createTable("keep").rootPageId();
    assert(db.records().enableCompactIndex("keep"));
    (void)db.createTable("discard");
    db.records().put("keep", "binary", std::vector<Byte>{0, 255, 0});
    db.records().put("keep", "empty", std::vector<Byte>{});
    db.records().put("keep", "third", std::vector<Byte>{3});
    db.records().put("discard", "first", std::vector<Byte>{1});
    db.records().put("discard", "second", std::vector<Byte>{2});
    const auto dropped = db.dropTable("discard"); assert(dropped);
    (void)db.checkConsistency();
  }
  exerciseIndependentRejection(source, directory.path, root);
  exerciseLifecycle(source, directory.path);
}
