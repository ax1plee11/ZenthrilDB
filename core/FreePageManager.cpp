#include "core/FreePageManager.hpp"

#include "storage/BinaryIO.hpp"
#include "storage/BinaryFormat.hpp"
#include "storage/PageDirectory.hpp"

#include <stdexcept>
#include <limits>
#include <algorithm>
#include <unordered_set>

namespace zenthrildb {

FreePageManager::FreePageManager(FileManager& fileManager, StorageMutationCoordinator& mutationCoordinator)
  : fileManager_(fileManager), mutationCoordinator_(&mutationCoordinator) {}

StorageMutationCoordinator& FreePageManager::mutations() const {
  if (!mutationCoordinator_) throw std::logic_error("Read-only free-page manager");
  return *mutationCoordinator_;
}

PageId FreePageManager::allocatePage() {
  auto operation = fileManager_.operation();
  std::lock_guard lock(mutex_);
  if (!freePages_.empty() && isCataloged(*freePages_.begin())) {
    throw std::invalid_argument("Cataloged free pages must be allocated through PageManager");
  }
  const auto beforeHeader = fileManager_.header();
  PageId pageId{};
  if (auto recycled = freePages_.acquire()) {
    pageId = *recycled;
  } else {
    if (beforeHeader.totalPages > std::numeric_limits<PageId>::max()) {
      throw std::overflow_error("Page identifier space exhausted");
    }
    pageId = static_cast<PageId>(beforeHeader.totalPages);
  }
  Page reserved;
  reserved.header().pageId = pageId;
  reserved.header().pageType = PageType::Reserved;
  const auto finalCount = std::max<std::uint64_t>(beforeHeader.totalPages,
    static_cast<std::uint64_t>(pageId) + 1);
  try { mutations().writePagesAtomically({reserved, serializeFreeListPage()}, beforeHeader, finalCount); }
  catch (...) { fileManager_.markFailed(); throw; }
  return pageId;
}

PageId FreePageManager::allocatePageDeferred() {
  auto operation = fileManager_.operation();
  std::lock_guard lock(mutex_);
  PageId pageId{};
  if (auto recycled = freePages_.acquire()) {
    pageId = *recycled;
  } else {
    auto candidate = fileManager_.header().totalPages;
    while (candidate <= std::numeric_limits<PageId>::max() &&
           pendingAllocations_.contains(static_cast<PageId>(candidate))) {
      ++candidate;
    }
    if (candidate > std::numeric_limits<PageId>::max()) {
      throw std::overflow_error("Page identifier space exhausted");
    }
    pageId = static_cast<PageId>(candidate);
  }
  if (!pendingAllocations_.insert(pageId).second) {
    throw std::logic_error("Page id is already reserved by an unfinished storage mutation");
  }
  return pageId;
}

void FreePageManager::completeDeferredAllocation(PageId pageId) {
  auto operation = fileManager_.operation();
  std::lock_guard lock(mutex_);
  if (pendingAllocations_.erase(pageId) != 1) {
    throw std::logic_error("Page id has no pending allocation");
  }
}

void FreePageManager::freePage(PageId pageId) {
  auto operation = fileManager_.operation();
  if (pageId < kFirstUserPageId || pageId >= fileManager_.header().totalPages) {
    throw std::invalid_argument("Free page id is outside the user page range");
  }
  const auto existing = fileManager_.readPage(pageId);
  if (existing.header().pageId != pageId) throw std::invalid_argument("Free page slot/id mismatch");
  if (existing.header().pageType == PageType::Free && freePages_.contains(pageId)) return;
  if (existing.header().pageType != PageType::Reserved || isCataloged(pageId)) {
    throw std::invalid_argument("Only standalone Reserved pages can be freed directly; use PageManager or dropTable");
  }
  freePageDeferred(pageId);
  Page page;
  page.header().pageId = pageId;
  page.header().pageType = PageType::Free;
  std::lock_guard lock(mutex_);
  try { mutations().writePagesAtomically({page, serializeFreeListPage()}); }
  catch (...) { fileManager_.markFailed(); throw; }
}

void FreePageManager::freePageDeferred(PageId pageId) {
  auto operation = fileManager_.operation();
  std::lock_guard lock(mutex_);
  if (pageId < kFirstUserPageId || pageId >= fileManager_.header().totalPages || pendingAllocations_.contains(pageId)) {
    throw std::invalid_argument("Reserved page cannot be added to free page list");
  }
  const auto page = fileManager_.readPage(pageId);
  if (page.header().pageId != pageId || page.header().pageType == PageType::Metadata ||
      page.header().pageType == PageType::Free) throw std::invalid_argument("Page cannot enter deferred free state");
  if (!freePages_.contains(pageId)) checkFreeListCapacityLocked(1);
  freePages_.add(pageId);
}

void FreePageManager::load() {
  std::lock_guard lock(mutex_);
  try { loadFreeListFromDisk(); }
  catch (...) { fileManager_.markFailed(); throw; }
}

void FreePageManager::save() {
  auto operation = fileManager_.operation();
  std::lock_guard lock(mutex_);
  persistFreeListToDisk();
}

Page FreePageManager::snapshotFreeListPage() const {
  std::lock_guard lock(mutex_);
  return serializeFreeListPage();
}

void FreePageManager::checkFreeListCapacity(std::size_t additionalPages) const {
  std::lock_guard lock(mutex_);
  checkFreeListCapacityLocked(additionalPages);
}

void FreePageManager::checkFreeListCapacityLocked(std::size_t additionalPages) const {
  constexpr auto capacity = (Page::kV2PayloadSize - format::kFreePageListEntriesOffset) / sizeof(PageId);
  if (freePages_.size() > capacity || additionalPages > capacity - freePages_.size()) {
    throw std::length_error("Database free-page list is full");
  }
}

Page FreePageManager::buildFreePage() const {
  Page page;
  page.header().version = Page::kFormatVersionV2;
  page.header().pageType = PageType::Free;
  page.header().usedBytes = 0;
  return page;
}

void FreePageManager::persistFreeListToDisk() {
  try { mutations().writePagesAtomically({serializeFreeListPage()}); }
  catch (...) { fileManager_.markFailed(); throw; }
}

Page FreePageManager::serializeFreeListPage() const {
  auto page = buildFreePage();
  page.header().pageId = kFreePageListPageId;
  auto payload = page.payload();
  std::size_t offset = 0;
  const auto version = format::kFreePageListFormatVersion;
  const auto count = static_cast<std::uint32_t>(freePages_.size());
  if (payload.size() < format::kFreePageListEntriesOffset) {
    throw std::runtime_error("Free page list payload is too small");
  }
  binary::writeLittleEndian<std::uint32_t>(payload, offset, version);
  binary::writeLittleEndian<std::uint32_t>(payload, offset, count);
  for (auto pageId : freePages_) {
    if (offset + sizeof(pageId) > payload.size()) {
      throw std::runtime_error("Free page list exceeds payload size");
    }
    binary::writeLittleEndian<PageId>(payload, offset, pageId);
  }
  page.header().usedBytes = static_cast<std::uint32_t>(offset);
  return page;
}

void FreePageManager::loadFreeListFromDisk() {
  freePages_ = FreePageList{};
  if (fileManager_.header().totalPages <= kFreePageListPageId) {
    return;
  }
  auto page = fileManager_.readPage(kFreePageListPageId);
  const auto payload = page.payload();
  if (payload.size() < format::kFreePageListEntriesOffset) {
    throw std::runtime_error("Free page list payload is truncated");
  }
  auto offset = std::size_t{0};
  const auto version = binary::readLittleEndian<std::uint32_t>(payload, offset);
  if (version != 0 && version != format::kFreePageListFormatVersion) {
    throw std::invalid_argument("Unsupported free page list format version");
  }
  const auto count = binary::readLittleEndian<std::uint32_t>(payload, offset);
  if (page.header().pageId != kFreePageListPageId || page.header().pageType != PageType::Free ||
      (version == 0 && (count != 0 || page.header().usedBytes != 0)) ||
      (version != 0 && page.header().usedBytes != format::kFreePageListEntriesOffset + std::uint64_t{count} * sizeof(PageId))) {
    throw std::invalid_argument("Free-list header or used length is invalid");
  }
  if (count > (payload.size() - format::kFreePageListEntriesOffset) / sizeof(PageId)) {
    throw std::invalid_argument("Free page list count exceeds payload capacity");
  }
  std::unordered_set<PageId> seen;
  for (std::uint32_t i = 0; i < count; ++i) {
    if (offset + sizeof(PageId) > payload.size()) {
      throw std::invalid_argument("Free page list is truncated");
    }
    const auto pageId = binary::readLittleEndian<PageId>(payload, offset);
    if (pageId < kFirstUserPageId || pageId >= fileManager_.header().totalPages || !seen.insert(pageId).second) {
      throw std::invalid_argument("Invalid or duplicate free page id");
    }
    const auto freePage = fileManager_.readPage(pageId);
    if (freePage.header().pageId != pageId || freePage.header().pageType != PageType::Free) {
      throw std::invalid_argument("Free-list references an occupied or incorrect physical page");
    }
    freePages_.add(pageId);
  }
}

bool FreePageManager::isCataloged(PageId id) const {
  const auto root = fileManager_.readPage(kPageDirectoryPageId);
  if (root.header().usedBytes == 0) return false; // Initial, uninitialized legacy directory.
  std::size_t offset = 0;
  const auto version = binary::readLittleEndian<std::uint32_t>(root.payload(), offset);
  PageDirectory directory;
  if (version == PageDirectory::kChainedVersion) {
    auto next = directory.deserializeChunk(root);
    PageId previous = kPageDirectoryPageId;
    while (next) {
      if (next <= previous || next >= fileManager_.header().totalPages) throw std::invalid_argument("Invalid directory continuation");
      previous = next;
      next = directory.deserializeChunk(fileManager_.readPage(next));
    }
  } else directory.deserialize(root.payload());
  return directory.get(id) != nullptr;
}

} // namespace zenthrildb
