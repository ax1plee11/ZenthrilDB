#include "core/DatabaseRuntime.hpp"
#include "tests/TestDatabaseFiles.hpp"
#include "storage/IoFaultInjector.hpp"
#include "storage/Page.hpp"
#include "storage/DatabaseHeader.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>

using namespace zenthrildb;

namespace {
void test_record_tail(bool indexed) {
  const auto path = std::filesystem::temp_directory_path() /
    ("zdb_tail_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".zdb");
  {
    DatabaseRuntime db(path, true);
    (void)db.createTable("records");
    if (indexed) assert(db.records().enableIndex("records"));
    db.records().put("records", "k", std::vector<Byte>(512, 0xab));
  }
  const std::vector<std::vector<Byte>> updates{{0, 42}, {}, std::vector<Byte>(800, 0xcd), {3}};
  for (const auto& value : updates) {
    {
      DatabaseRuntime db(path);
      db.records().put("records", "k", value);
    }
    // Inspect the persisted REC1 page before any reopening could repair it.
    std::ifstream input(path, std::ios::binary);
    input.seekg(DatabaseHeader::serializedSize());
    std::array<Byte, kDefaultPageSize> image{};
    unsigned records = 0;
    while (input.read(reinterpret_cast<char*>(image.data()), image.size())) {
      Page page;
      page.deserialize(image);
      if (page.header().pageType != PageType::Overflow) continue;
      ++records;
      const auto tail = page.payload().subspan(page.header().usedBytes);
      if (!std::all_of(tail.begin(), tail.end(), [](Byte b) { return b == 0; }))
        throw std::runtime_error("Nonzero bytes after end of stored record");
    }
    assert(input.eof() && input.gcount() == 0 && records == 1);
    input.close();
    DatabaseRuntime reopened(path);
    assert(reopened.records().get("records", "k") == value);
    (void)reopened.checkConsistency();
  }
  removeTestDatabaseArtifacts(path);
}

void test_snapshot_backup() {
  const auto directory = std::filesystem::temp_directory_path() /
    ("zenthrildb_snapshot_backup_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  if (!std::filesystem::create_directory(directory)) {
    throw std::runtime_error("Failed to create snapshot backup test directory");
  }
  const auto database = directory / "source.zdb";
  const auto snapshotDirectory = directory / "snapshot";
  const auto backupDirectory = directory / "backup";
  const auto snapshot = snapshotDirectory / database.filename();
  const auto backup = backupDirectory / database.filename();
  const std::vector<Byte> captured{2, 4, 8};
  {
    DatabaseRuntime runtime(database, true);
    (void)runtime.createTable("records");
    runtime.records().put("records", "key", std::vector<Byte>{1, 3, 5});
  }
  DatabaseRuntime::snapshotTo(database, snapshotDirectory);
  {
    DatabaseRuntime runtime(snapshot);
    runtime.records().put("records", "key", captured);
    runtime.backupTo(backupDirectory);
  }
  const auto readBytes = [](const auto& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Failed to read snapshot backup test file");
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  };
  assert(readBytes(backup) == readBytes(snapshot));
  assert(readBytes(databaseWalPath(backup)) == readBytes(databaseWalPath(snapshot)));
  assert(readBytes(snapshotBaselinePath(backup)) == readBytes(snapshotBaselinePath(snapshot)));
  assert(readBytes(snapshotManifestPath(backup)) == readBytes(snapshotManifestPath(snapshot)));
  assert(DatabaseRuntime::verifySnapshot(backup) == DatabaseRuntime::verifySnapshot(snapshot));
  {
    DatabaseRuntime restored(backup);
    assert(restored.records().get("records", "key") == captured);
    (void)restored.checkConsistency();
  }
  for (const auto& path : {snapshot, backup}) {
    removeTestDatabaseArtifacts(path);
    std::filesystem::remove(snapshotBaselinePath(path));
    std::filesystem::remove(snapshotManifestPath(path));
    std::filesystem::remove(path.parent_path());
  }
  removeTestDatabaseArtifacts(database);
  std::filesystem::remove(directory);
}

void test_read_only_verification() {
  const auto path = std::filesystem::temp_directory_path() /
    ("zenthrildb_verify_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".zdb");
  const auto wal = databaseWalPath(path);
  const std::vector<Byte> value{1, 3, 5};
  {
    DatabaseRuntime runtime(path, true);
    (void)runtime.createTable("records");
    runtime.records().put("records", "key", value);
  }
  const auto readBytes = [](const auto& filePath) {
    std::ifstream file(filePath, std::ios::binary);
    if (!file) throw std::runtime_error("Failed to read verification test file");
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  };
  const auto dataBefore = readBytes(path);
  const auto walBefore = readBytes(wal);
  for (int attempt = 0; attempt < 2; ++attempt) {
    const auto report = DatabaseRuntime::verifyDatabase(path);
    assert(report.pagesChecked == kFirstUserPageId + 2);
    assert(report.walRecordsChecked > 0);
    assert(readBytes(path) == dataBefore && readBytes(wal) == walBefore);
  }
  {
    // Simulate a partial final WAL write in a temporary test database.
    std::ofstream tail(wal, std::ios::binary | std::ios::app);
    tail.put(char{0});
    tail.close();
    if (!tail) throw std::runtime_error("Failed to write verification test tail");
  }
  const auto incompleteWal = readBytes(wal);
  bool rejected = false;
  try { (void)DatabaseRuntime::verifyDatabase(path); }
  catch (const std::runtime_error& error) {
    rejected = std::string_view(error.what()).find("incomplete WAL tail") != std::string_view::npos;
  }
  assert(rejected);
  assert(readBytes(path) == dataBefore && readBytes(wal) == incompleteWal);
  {
    DatabaseRuntime recovered(path);
    assert(recovered.records().get("records", "key") == value);
  }
  assert(readBytes(wal) == walBefore);
  assert(DatabaseRuntime::verifyDatabase(path).walRecordsChecked > 0);
  removeTestDatabaseArtifacts(path);
}

void test_directory_growth() {
  const auto path = std::filesystem::temp_directory_path() /
    ("zenthrildb_directory_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".zdb");
  const auto key = [](std::size_t index) { return "key-" + std::to_string(index); };
  const std::vector<Byte> value{0, 42, 255};
  constexpr auto firstSpill = PageDirectory::kSinglePageCapacity - 1; // The table root uses one entry.
  constexpr auto records = 2 * PageDirectory::kChunkCapacity;
  {
    DatabaseRuntime runtime(path, true);
    (void)runtime.createTable("records");
    for (std::size_t i = 0; i < firstSpill; ++i) runtime.records().put("records", key(i), value);
    assert(runtime.checkConsistency().pagesChecked == kFirstUserPageId + firstSpill + 1);
  }
  {
    DatabaseRuntime runtime(path);
    for (std::size_t i = firstSpill; i < records; ++i) runtime.records().put("records", key(i), value);
    assert(runtime.checkConsistency().pagesChecked == kFirstUserPageId + records + 3);
  }
  {
    DatabaseRuntime runtime(path);
    assert(runtime.renameTable("records", "renamed"));
    const auto rows = runtime.records().scan("renamed");
    assert(rows.size() == records);
    for (const auto& row : rows) assert(row.second == value);
    assert(runtime.records().get("renamed", key(firstSpill)) == value);
  }
  {
    DatabaseRuntime runtime(path);
    assert(runtime.records().scan("renamed").size() == records);
    assert(runtime.dropTable("renamed"));
    (void)runtime.createTable("reused");
    runtime.records().put("reused", "test", value);
    assert(runtime.checkConsistency().pagesChecked == kFirstUserPageId + records + 3);
  }
  {
    DatabaseRuntime runtime(path);
    assert(!runtime.tableExists("renamed"));
    assert(runtime.records().get("reused", "test") == value);
    assert(runtime.checkConsistency().pagesChecked == kFirstUserPageId + records + 3);
  }
  removeTestDatabaseArtifacts(path);
}
} // namespace

void test_database_runtime() {
  test_record_tail(false);
  test_record_tail(true);
  const auto path = std::filesystem::temp_directory_path() /
    ("zenthrildb_runtime_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".zdb");
  removeTestDatabaseArtifacts(path);
  auto backupDirectory = path;
  backupDirectory += ".backup";
#ifdef ZENTHRILDB_ENABLE_FAULT_INJECTION
  for (const std::size_t failWriteAt : {1, 2, 3, 4}) {
    const auto crashPath = std::filesystem::temp_directory_path() /
      ("zenthrildb_record_fault_" + std::to_string(failWriteAt) + "_" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".zdb");
    removeTestDatabaseArtifacts(crashPath);
    {
      DatabaseRuntime runtime(crashPath, true);
      (void)runtime.createTable("records");
      runtime.records().put("records", "stable", std::vector<Byte>{1, 2, 3});
      // Only reuse changes the free list and generates a fourth page write.
      if (failWriteAt == 4) {
        runtime.records().put("records", "recycle", {});
        assert(runtime.records().erase("records", "recycle"));
      }
      const std::vector<Byte> value{4, 5, 6};
      IoFaultInjector::arm(IoFaultPoint::PageWrite, failWriteAt);
      bool injectedFailure = false;
      try { runtime.records().put("records", "interrupted", value); }
      catch (const std::runtime_error&) { injectedFailure = true; }
      assert(injectedFailure);
    }
    {
      DatabaseRuntime recovered(crashPath);
      assert(!recovered.records().get("records", "interrupted"));
      assert(recovered.records().get("records", "stable") == (std::vector<Byte>{1, 2, 3}));
      assert(recovered.checkConsistency().pagesChecked == kFirstUserPageId + 2 + (failWriteAt == 4));
      recovered.records().put("records", "after-recovery", std::vector<Byte>{10});
    }
    {
      DatabaseRuntime recoveredAgain(crashPath);
      assert(recoveredAgain.records().get("records", "after-recovery") == (std::vector<Byte>{10}));
      assert(recoveredAgain.records().get("records", "stable") == (std::vector<Byte>{1, 2, 3}));
      assert(!recoveredAgain.records().get("records", "interrupted"));
    }
    removeTestDatabaseArtifacts(crashPath);
  }
  for (const std::size_t failWriteAt : {1, 2, 3, 4}) {
    const auto crashPath = std::filesystem::temp_directory_path() /
      ("zenthrildb_erase_fault_" + std::to_string(failWriteAt) + "_" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".zdb");
    removeTestDatabaseArtifacts(crashPath);
    const std::vector<Byte> value{7, 8, 9};
    {
      DatabaseRuntime runtime(crashPath, true);
      (void)runtime.createTable("records");
      runtime.records().put("records", "preserve", value);
      IoFaultInjector::arm(IoFaultPoint::PageWrite, failWriteAt);
      bool injectedFailure = false;
      try { (void)runtime.records().erase("records", "preserve"); }
      catch (const std::runtime_error&) { injectedFailure = true; }
      assert(injectedFailure);
    }
    {
      DatabaseRuntime recovered(crashPath);
      assert(recovered.records().get("records", "preserve") == value);
      (void)recovered.checkConsistency();
    }
    removeTestDatabaseArtifacts(crashPath);
  }
#endif
  {
    DatabaseRuntime runtime(path, true);
    (void)runtime.createTable("records");
    const std::vector<Byte> firstValue{1, 2, 3};
    runtime.records().put("records", "alpha", firstValue);
    const auto firstRead = runtime.records().get("records", "alpha");
    assert(firstRead && *firstRead == firstValue);
    const std::vector<Byte> updatedValue{9, 8, 7, 6};
    runtime.records().put("records", "alpha", updatedValue);
    assert(runtime.records().get("records", "alpha") == updatedValue);
    const std::string binaryKey("alpha\0x", 7);
    assert(!runtime.records().get("records", binaryKey));
    runtime.records().put("records", binaryKey, firstValue);
    assert(runtime.records().get("records", binaryKey) == firstValue);
    assert(runtime.records().erase("records", "alpha"));
    assert(!runtime.records().get("records", "alpha"));
    runtime.records().put("records", "alpha", updatedValue);
    assert(runtime.records().get("records", "alpha") == updatedValue);
    assert(runtime.records().get("records", binaryKey) == firstValue);
    assert(runtime.records().erase("records", binaryKey));
    assert(!runtime.records().get("records", binaryKey));
    assert(runtime.records().scan("records").size() == 1);
    const std::vector<Byte> emptyValue{};
    runtime.records().put("records", "empty-value", emptyValue);
    assert(runtime.records().get("records", "empty-value") == emptyValue);
    (void)runtime.createTable("rename-source");
    runtime.records().put("rename-source", "rename-key", firstValue);
    assert(runtime.renameTable("rename-source", "rename-target"));
    assert(runtime.records().get("rename-target", "rename-key") == firstValue);
    assert(!runtime.records().get("records", "missing"));
    assert(!runtime.records().erase("records", "missing"));
    bool emptyKeyRejected = false;
    try { runtime.records().put("records", "", firstValue); }
    catch (const std::invalid_argument&) { emptyKeyRejected = true; }
    assert(emptyKeyRejected);
    bool oversizedValueRejected = false;
    try {
      const std::vector<Byte> tooLarge(Page::kV2PayloadSize, 0xAA);
      runtime.records().put("records", "large", tooLarge);
    } catch (const std::length_error&) { oversizedValueRejected = true; }
    assert(oversizedValueRejected);
    (void)runtime.checkConsistency();
    runtime.backupTo(backupDirectory);
#ifndef _WIN32
    const auto permissions = std::filesystem::status(backupDirectory).permissions();
    using std::filesystem::perms;
    assert((permissions & (perms::group_all | perms::others_all)) == perms::none);
#endif
    bool existingBackupRejected = false;
    try { runtime.backupTo(backupDirectory); }
    catch (const std::invalid_argument&) { existingBackupRejected = true; }
    assert(existingBackupRejected);
  }
  {
    DatabaseRuntime runtime(path);
    const std::vector<Byte> expectedValue{9, 8, 7, 6};
    assert(runtime.records().get("records", "alpha") == expectedValue);
    const std::vector<Byte> firstValue{1, 2, 3};
    assert(runtime.records().get("rename-target", "rename-key") == firstValue);
    (void)runtime.checkConsistency();
    assert(runtime.records().erase("records", "alpha"));
    assert(runtime.records().erase("records", "empty-value"));
    assert(!runtime.records().get("records", "alpha"));
    assert(runtime.records().scan("records").empty());
    runtime.records().put("records", "alpha", expectedValue);
    assert(runtime.records().get("records", "alpha") == expectedValue);
    runtime.records().put("records", "drop-me", expectedValue);
    assert(runtime.dropTable("records"));
    assert(!runtime.tableExists("records"));
    (void)runtime.checkConsistency();
  }
  const auto backupPath = backupDirectory / path.filename();
  {
    DatabaseRuntime backup(backupPath);
    assert(backup.records().get("records", "alpha") == (std::vector<Byte>{9, 8, 7, 6}));
    assert(backup.records().get("rename-target", "rename-key") == (std::vector<Byte>{1, 2, 3}));
    (void)backup.checkConsistency();
  }
  removeTestDatabaseArtifacts(backupPath);
  std::filesystem::remove(backupDirectory);
  removeTestDatabaseArtifacts(path);
  test_snapshot_backup();
  test_read_only_verification();
  test_directory_growth();
}
