#include "core/BufferManager.hpp"
#include "core/FileManager.hpp"
#include "tests/TestDatabaseFiles.hpp"

#include <cassert>
#include <filesystem>
#include <stdexcept>

using namespace zenthrildb;

void test_buffer_manager() {
  const auto path = std::filesystem::temp_directory_path() / "zenthrildb_buffer_test.zdb";
  removeTestDatabaseArtifacts(path);

  FileManager fm;
  fm.createDatabase(path);

  Page page;
  page.header().pageId = kDatabaseMetadataPageId;
  page.header().pageType = PageType::Metadata;
  page.header().usedBytes = 4;
  fm.writePage(page);

  {
  BufferManager buffer(fm, 2);
  auto& cached = buffer.pin(kDatabaseMetadataPageId);
  assert(cached.header().pageId == kDatabaseMetadataPageId);
  assert(cached.header().pageType == PageType::Metadata);
  buffer.unpin(kDatabaseMetadataPageId);
  buffer.flushAll();

  {
    auto guard = buffer.pinGuard(kDatabaseMetadataPageId);
    assert(guard.valid());
    assert(guard.page().header().pageId == kDatabaseMetadataPageId);
    guard.page().header().usedBytes = 8;
    guard.markDirty();
  }

  Page another;
  another.header().pageId = kPageDirectoryPageId;
  another.header().pageType = PageType::Metadata;
  fm.writePage(another);

  Page third;
  third.header().pageId = kFirstUserPageId;
  third.header().pageType = PageType::Metadata;
  fm.writePage(third);
  }

  {
  BufferManager smallBuffer(fm, 1);
  {
    auto guard = smallBuffer.pinGuard(kDatabaseMetadataPageId);
    assert(guard.page().header().pageId == kDatabaseMetadataPageId);
  }
  auto secondGuard = smallBuffer.pinGuard(kPageDirectoryPageId);
  assert(secondGuard.page().header().pageId == kPageDirectoryPageId);
  }

  // Both pages are dirty. A hit on page 1 must protect it from eviction.
  {
    BufferManager cache(fm, 2);
    auto dirty = [&](PageId id, Byte marker) {
      auto guard = cache.pinGuard(id);
      guard.page().header().usedBytes = 1;
      guard.page().payload()[0] = marker;
      guard.markDirty();
    };
    dirty(kDatabaseMetadataPageId, 11);
    dirty(kPageDirectoryPageId, 22);
    (void)cache.pinGuard(kDatabaseMetadataPageId);
    (void)cache.pinGuard(kFirstUserPageId);
    if (fm.readPage(kPageDirectoryPageId).payload()[0] != 22 ||
        fm.readPage(kDatabaseMetadataPageId).payload()[0] == 11) {
      throw std::runtime_error("LRU must write back page 2 and retain page 1");
    }
    cache.flushAll();
    assert(fm.readPage(kDatabaseMetadataPageId).payload()[0] == 11);
  }
  {
    BufferManager cache(fm, 2);
    auto pinned = cache.pinGuard(kDatabaseMetadataPageId);
    (void)cache.pinGuard(kPageDirectoryPageId);
    (void)cache.pinGuard(kFirstUserPageId);
    assert(&pinned.page() == &cache.pinGuard(kDatabaseMetadataPageId).page());
    assert(pinned.page().payload()[0] == 11);
  }
  fm.closeDatabase();
  removeTestDatabaseArtifacts(path);
}
