#include "core/BufferManager.hpp"
#include "core/DatabaseRuntime.hpp"
#include "core/FreePageManager.hpp"
#include "core/MetadataManager.hpp"
#include "core/PageManager.hpp"
#include "core/StorageConsistencyChecker.hpp"
#include "storage/DatabaseWalPath.hpp"
#include "storage/IoFaultInjector.hpp"
#include "tests/TestDatabaseFiles.hpp"
#include "transaction/StorageMutationCoordinator.hpp"
#include "transaction/TransactionManager.hpp"
#include "wal/LogManager.hpp"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

using namespace zenthrildb;

namespace {
template<class Function> void mustReject(Function&& function) {
  bool rejected = false;
  try { function(); }
  catch (const std::exception&) { rejected = true; }
  assert(rejected);
}

std::string diskBytes(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) throw std::runtime_error("Cannot read metadata test artifact");
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::filesystem::path testPath(const std::string& label) {
  return std::filesystem::temp_directory_path() /
    ("zenthrildb_stage8_" + label + "_" +
     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".zdb");
}

void test_catalog_and_free_page_boundaries() {
  const auto path = testPath("boundaries");
  {
    FileManager files;
    files.createDatabase(path);
    LogManager wal(databaseWalPath(path), files.ownership());
    TransactionManager transactions(wal);
    StorageMutationCoordinator mutations(files, wal, transactions);
    FreePageManager freePages(files, mutations);
    freePages.load();
    MetadataManager metadata(files, freePages, mutations);
    PageManager pages(files, freePages, metadata);

    const auto standalone = freePages.allocatePage();
    freePages.freePage(standalone);
    freePages.freePage(standalone); // The public standalone operation remains idempotent.
    assert(freePages.freePages().size() == 1);
    const auto recycled = freePages.allocatePage();
    assert(recycled == standalone);
    freePages.freePage(recycled);
    const auto table = metadata.createTable("keep");
    assert(table.rootPageId() == standalone);
    files.flush();
    const auto beforeDatabase = diskBytes(path);
    const auto beforeWal = diskBytes(databaseWalPath(path));

    for (const auto id : {PageId{0}, kDatabaseMetadataPageId, kPageDirectoryPageId,
                          kFreePageListPageId, static_cast<PageId>(files.header().totalPages),
                          std::numeric_limits<PageId>::max()}) {
      mustReject([&] { freePages.freePage(id); });
    }
    mustReject([&] { freePages.freePage(table.rootPageId()); });
    mustReject([&] { pages.freePage(table.rootPageId()); });
    auto wrongRoot = table;
    wrongRoot.setRootPageId(table.rootPageId() + 1);
    mustReject([&] { metadata.updateMetadata(wrongRoot); });
    const TableMetadata wrongIdentity(table.tableId() + 1, table.name(), table.rootPageId());
    mustReject([&] { metadata.updateMetadata(wrongIdentity); });
    auto wrongType = pages.readPage(table.rootPageId());
    wrongType.header().pageType = PageType::Index;
    mustReject([&] { pages.writePage(wrongType); });
    mustReject([&] { (void)metadata.createTable(""); });
    assert(metadata.getTable("keep")->tableId() == table.tableId());
    assert(metadata.getTable("keep")->rootPageId() == table.rootPageId());
    assert(freePages.freePages().empty());
    assert(diskBytes(path) == beforeDatabase);
    assert(diskBytes(databaseWalPath(path)) == beforeWal);
    (void)StorageConsistencyChecker{}.check(files, freePages, metadata, wal);

    assert(metadata.deleteTable("keep"));
    assert(freePages.freePages().contains(table.rootPageId()));
    const auto droppedDatabase = diskBytes(path);
    const auto droppedWal = diskBytes(databaseWalPath(path));
    // A catalogued Free entry must be updated by the same mutation as its reuse.
    mustReject([&] { (void)freePages.allocatePage(); });
    assert(freePages.freePages().contains(table.rootPageId()));
    assert(diskBytes(path) == droppedDatabase);
    assert(diskBytes(databaseWalPath(path)) == droppedWal);
    const auto replacement = metadata.createTable("replacement");
    assert(replacement.rootPageId() == table.rootPageId());
    assert(freePages.freePages().empty());
    (void)StorageConsistencyChecker{}.check(files, freePages, metadata, wal);
    wal.close();
    files.closeDatabase();
  }
  removeTestDatabaseArtifacts(path);
}

void test_rename_preconditions_do_not_poison_catalog() {
  const auto path = testPath("rename_preconditions");
  {
    DatabaseRuntime runtime(path, true);
    (void)runtime.createTable("first");
    (void)runtime.createTable("second");
    const std::vector<Byte> value{0, 17, 255};
    runtime.records().put("first", "saved", value);
    const auto beforeDatabase = diskBytes(path);
    const auto beforeWal = diskBytes(databaseWalPath(path));
    for (const auto& destination : {std::string("first"), std::string("second"), std::string(),
                                    std::string(TableMetadata::kMaxNameLength + 1, 'x')}) {
      mustReject([&] { (void)runtime.renameTable("first", destination); });
      assert(runtime.tableExists("first"));
      assert(runtime.tableExists("second"));
      assert(runtime.listTables().size() == 2);
      assert(runtime.records().get("first", "saved") == value);
      assert(diskBytes(path) == beforeDatabase);
      assert(diskBytes(databaseWalPath(path)) == beforeWal);
      (void)runtime.checkConsistency();
    }
    assert(runtime.renameTable("first", "renamed"));
    assert(runtime.records().get("renamed", "saved") == value);
  }
  {
    DatabaseRuntime reopened(path);
    assert(reopened.tableExists("renamed"));
    assert(reopened.tableExists("second"));
    assert(!reopened.tableExists("first"));
    assert(reopened.records().get("renamed", "saved") == std::vector<Byte>({0, 17, 255}));
    (void)reopened.checkConsistency();
  }
  removeTestDatabaseArtifacts(path);
}

void test_failed_ram_mutation_hides_catalog() {
#ifdef ZENTHRILDB_ENABLE_FAULT_INJECTION
  for (const bool drop : {false, true}) {
    const auto path = testPath(drop ? "drop_ram_failure" : "create_ram_failure");
    {
      FileManager files;
      files.createDatabase(path, true);
      LogManager wal(databaseWalPath(path), files.header(), files.walIdentity(), false, files.ownership());
      TransactionManager transactions(wal);
      StorageMutationCoordinator mutations(files, wal, transactions);
      FreePageManager freePages(files, mutations);
      freePages.load();
      MetadataManager metadata(files, freePages, mutations);
      (void)metadata.createTable("keep");
      files.flush();
      const auto beforeDatabase = diskBytes(path);
      const auto beforeWal = diskBytes(databaseWalPath(path));
      IoFaultInjector::arm(IoFaultPoint::MutationPrepared);
      mustReject([&] {
        if (drop) (void)metadata.deleteTable("keep");
        else (void)metadata.createTable("added");
      });
      assert(!IoFaultInjector::isArmed(IoFaultPoint::MutationPrepared));
      IoFaultInjector::clear();
      // The RAM catalog already changed, but no uncommitted view may escape.
      mustReject([&] { (void)metadata.getTable("keep"); });
      mustReject([&] { (void)metadata.getTable("added"); });
      mustReject([&] { (void)metadata.tableExists("keep"); });
      mustReject([&] { (void)metadata.tableExists("added"); });
      mustReject([&] { (void)metadata.listTables(); });
      mustReject([&] { (void)metadata.createTable("later"); });
      assert(diskBytes(path) == beforeDatabase);
      assert(diskBytes(databaseWalPath(path)) == beforeWal);
      wal.close();
      try { files.closeDatabase(); } catch (const std::exception&) {}
      assert(!files.isOpen());
    }
    {
      DatabaseRuntime reopened(path);
      assert(reopened.tableExists("keep"));
      assert(!reopened.tableExists("added"));
      assert(!reopened.tableExists("later"));
      (void)reopened.checkConsistency();
    }
    removeTestDatabaseArtifacts(path);
  }
#endif
}

void test_orphan_overflow_refuses_runtime_open() {
  for (const bool unknownOwner : {false, true}) {
    const auto path = testPath(unknownOwner ? "orphan_unknown_owner" : "orphan_known_owner");
    {
      FileManager files;
      files.createDatabase(path, true);
      LogManager wal(databaseWalPath(path), files.header(), files.walIdentity(), false, files.ownership());
      TransactionManager transactions(wal);
      StorageMutationCoordinator mutations(files, wal, transactions);
      FreePageManager freePages(files, mutations);
      freePages.load();
      MetadataManager metadata(files, freePages, mutations);
      (void)metadata.createTable("keep");
      PageManager pages(files, freePages, metadata);
      // Low-level fixtures can create pages without a RecordManager chain. A
      // production runtime must reject these, even with valid WAL and page CRC.
      (void)pages.allocatePage(PageType::Overflow, unknownOwner ? "missing" : "keep");
      (void)StorageConsistencyChecker{}.check(files, freePages, metadata, wal);
      wal.close();
      files.closeDatabase();
    }
    const auto beforeDatabase = diskBytes(path);
    const auto beforeWal = diskBytes(databaseWalPath(path));
    for (int attempt = 0; attempt < 2; ++attempt) {
      bool rejectedAsOrphan = false;
      try { DatabaseRuntime runtime(path); }
      catch (const std::runtime_error& error) {
        rejectedAsOrphan = std::string(error.what()).find("Allocated record page is not reachable") != std::string::npos;
      }
      assert(rejectedAsOrphan);
      assert(diskBytes(path) == beforeDatabase);
      assert(diskBytes(databaseWalPath(path)) == beforeWal);
    }
    removeTestDatabaseArtifacts(path);
  }
}

void test_clean_cache_refresh_and_dirty_conflict() {
  const auto path = testPath("cache");
  FileManager files;
  files.createDatabase(path);
  Page page;
  page.header().pageId = kDatabaseMetadataPageId;
  page.header().pageType = PageType::Metadata;
  page.header().usedBytes = 1;
  page.payload()[0] = 1;
  files.writePage(page);
  {
    BufferManager cache(files, 1);
    {
      auto guard = cache.pinGuard(page.header().pageId);
      assert(guard.page().payload()[0] == 1);
    }
    page.payload()[0] = 2;
    files.writePage(page);
    {
      auto guard = cache.pinGuard(page.header().pageId);
      assert(guard.page().payload()[0] == 2); // Unpinned clean image is refreshed.
      guard.page().payload()[0] = 3;
      guard.markDirty();
    }
    page.payload()[0] = 4;
    files.writePage(page);
    files.flush();
    const auto before = diskBytes(path);
    mustReject([&] { cache.flushAll(); });
    assert(diskBytes(path) == before);
    assert(files.readPage(page.header().pageId).payload()[0] == 4);
    mustReject([&] { (void)cache.pin(page.header().pageId); });
  }
  files.closeDatabase();
  removeTestDatabaseArtifacts(path);
}

void test_pinned_cache_conflict() {
  const auto path = testPath("pinned");
  FileManager files;
  files.createDatabase(path);
  {
    BufferManager cache(files, 1);
    auto guard = cache.pinGuard(kDatabaseMetadataPageId);
    auto changed = files.readPage(kDatabaseMetadataPageId);
    changed.payload()[0] = 42;
    changed.header().usedBytes = 1;
    files.writePage(changed);
    files.flush();
    const auto before = diskBytes(path);
    mustReject([&] { (void)cache.pin(kDatabaseMetadataPageId); });
    mustReject([&] { cache.flushAll(); });
    assert(diskBytes(path) == before);
    guard.release();
  }
  files.closeDatabase();
  removeTestDatabaseArtifacts(path);
}

void test_bound_cache_cannot_bypass_wal() {
  const auto path = testPath("bound_cache");
  FileManager files;
  files.createDatabase(path, true);
  files.flush();
  const auto before = diskBytes(path);
  const auto beforePage = files.readPage(kDatabaseMetadataPageId).serialize();
  {
    BufferManager cache(files, 1);
    auto guard = cache.pinGuard(kDatabaseMetadataPageId);
    guard.page().payload()[0] = 17;
    guard.page().header().usedBytes = 1;
    mustReject([&] { guard.markDirty(); });
    guard.release();
    mustReject([&] { cache.flushAll(); });
  }
  assert(files.readPage(kDatabaseMetadataPageId).serialize() == beforePage);
  assert(diskBytes(path) == before);
  files.closeDatabase();
  removeTestDatabaseArtifacts(path);
}

void writeWord(std::span<Byte> bytes, std::size_t offset, std::uint32_t value) {
  for (std::size_t i = 0; i < 4; ++i) bytes[offset + i] = static_cast<Byte>(value >> (8 * i));
}

void test_malformed_free_list_rejected() {
  enum class Corruption { ReservedId, PastEndId, Duplicate, Occupied, UsedLength };
  for (const auto corruption : {Corruption::ReservedId, Corruption::PastEndId, Corruption::Duplicate,
                                Corruption::Occupied, Corruption::UsedLength}) {
    const auto path = testPath("invalid_freelist");
    {
      FileManager files;
      files.createDatabase(path);
      LogManager wal(databaseWalPath(path), files.ownership());
      TransactionManager transactions(wal);
      StorageMutationCoordinator mutations(files, wal, transactions);
      FreePageManager freePages(files, mutations);
      freePages.load();
      const auto first = freePages.allocatePage();
      const auto occupied = freePages.allocatePage();
      freePages.freePage(first);
      auto list = files.readPage(kFreePageListPageId);
      if (corruption == Corruption::ReservedId) writeWord(list.payload(), 8, kPageDirectoryPageId);
      if (corruption == Corruption::PastEndId) writeWord(list.payload(), 8, static_cast<PageId>(files.header().totalPages));
      if (corruption == Corruption::Occupied) writeWord(list.payload(), 8, occupied);
      if (corruption == Corruption::Duplicate) {
        writeWord(list.payload(), 4, 2);
        writeWord(list.payload(), 12, first);
        list.header().usedBytes = 16;
      }
      if (corruption == Corruption::UsedLength) list.header().usedBytes = 8;
      // Deliberately inject a structurally invalid but correctly checksummed page.
      files.writePage(list);
      files.flush();
      const auto before = diskBytes(path);
      const auto beforeWal = diskBytes(databaseWalPath(path));
      mustReject([&] { freePages.load(); });
      mustReject([&] { (void)files.readPage(first); }); // A partially loaded pool is unusable.
      assert(diskBytes(path) == before);
      assert(diskBytes(databaseWalPath(path)) == beforeWal);
      wal.close();
      // The failed handle must still release ownership, although close reports its failure.
      try { files.closeDatabase(); } catch (const std::exception&) {}
      assert(!files.isOpen());
    }
    removeTestDatabaseArtifacts(path);
  }
}
} // namespace

void test_metadata_atomicity() {
  test_catalog_and_free_page_boundaries();
  test_rename_preconditions_do_not_poison_catalog();
  test_failed_ram_mutation_hides_catalog();
  test_orphan_overflow_refuses_runtime_open();
  test_clean_cache_refresh_and_dirty_conflict();
  test_pinned_cache_conflict();
  test_bound_cache_cannot_bypass_wal();
  test_malformed_free_list_rejected();
}
