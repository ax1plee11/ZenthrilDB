#include <unordered_map>
#include "core/PageManager.hpp"
#include "storage/StorageLimits.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <stdexcept>
#include <utility>

namespace zenthrildb {

PageManager::PageManager(FileManager& fileManager, FreePageManager& freePageManager, MetadataManager& metadataManager)
  : fileManager_(fileManager), freePageManager_(freePageManager), metadataManager_(metadataManager) {}

Page PageManager::allocatePage(PageType type) {
  return allocatePage(type, {});
}

Page PageManager::allocatePage(PageType type, std::string owner) {
  std::lock_guard lock(mutex_);
  // Serialize this manager's callers before attempting fail-fast file ownership.
  auto operation = fileManager_.operation();
  if (type != PageType::Table && type != PageType::Index && type != PageType::Overflow) {
    throw std::invalid_argument("PageManager can allocate only user data page types");
  }
  try {
  const auto beforeHeader = fileManager_.header();
  Page page;
  page.header().pageId = freePageManager_.allocatePageDeferred();
  page.header().pageType = type;
  page.header().usedBytes = 0;
  const auto resultingPageCount = std::max<std::uint64_t>(beforeHeader.totalPages,
    static_cast<std::uint64_t>(page.header().pageId) + 1);
  metadataManager_.registerPage(makeDirectoryEntry(page, owner, PageStatus::InUse),
    {page}, beforeHeader, resultingPageCount);
  freePageManager_.completeDeferredAllocation(page.header().pageId);
  dirtyPages_.insert(page.header().pageId);
  return page;
  } catch (...) { fileManager_.markFailed(); throw; }
}

void PageManager::freePage(PageId pageId) {
  std::lock_guard lock(mutex_);
  auto operation = fileManager_.operation();
  if (pageId < kFirstUserPageId) {
    throw std::runtime_error("Reserved pages cannot be freed");
  }
  const auto* entry = metadataManager_.pageDirectory().get(pageId);
  if (entry == nullptr || entry->status != PageStatus::InUse) {
    throw std::invalid_argument("Only an allocated user page can be freed");
  }
  if (metadataManager_.tableExists(entry->ownerTable)) {
    throw std::invalid_argument("Catalog-owned pages must be unlinked or dropped atomically");
  }
  if (fileManager_.readPage(pageId).header().pageType == PageType::Free) {
    throw std::invalid_argument("Page is already free");
  }
  Page freePage;
  freePage.header().pageId = pageId;
  freePage.header().pageType = PageType::Free;
  freePage.header().usedBytes = 0;
  try {
  freePageManager_.freePageDeferred(pageId);
  metadataManager_.registerPage(makeDirectoryEntry(freePage, {}, PageStatus::Free), {freePage});
  dirtyPages_.erase(pageId);
  } catch (...) { fileManager_.markFailed(); throw; }
}

void PageManager::allocatePageAndWrite(Page page, std::string owner, Page updatedPage,
                                      const std::function<void(Page&, PageId)>& linkPage) {
  std::lock_guard lock(mutex_);
  auto operation = fileManager_.operation();
  const auto* entry = metadataManager_.pageDirectory().get(updatedPage.header().pageId);
  if (entry == nullptr || entry->status != PageStatus::InUse || entry->pageType != updatedPage.header().pageType) {
    throw std::invalid_argument("Page link must belong to an allocated page");
  }

  const auto beforeHeader = fileManager_.header();
  try {
    const auto pageId = freePageManager_.allocatePageDeferred();
    page.header().pageId = pageId;
    linkPage(updatedPage, pageId);
    const auto resultingPageCount = std::max(beforeHeader.totalPages, std::uint64_t{pageId} + 1);
    auto newEntry = makeDirectoryEntry(page, std::move(owner), PageStatus::InUse);
    metadataManager_.registerPage(newEntry, {page, updatedPage}, beforeHeader, resultingPageCount);
    freePageManager_.completeDeferredAllocation(pageId);
  } catch (...) {
    fileManager_.markFailed();
    throw;
  }
}

void PageManager::freePageAndWrite(PageId pageId, const Page& updatedPage) {
  std::lock_guard lock(mutex_);
  auto operation = fileManager_.operation();
  if (pageId < kFirstUserPageId || updatedPage.header().pageId == pageId) {
    throw std::invalid_argument("Invalid page ids for atomic unlink/free mutation");
  }
  const auto* freeEntry = metadataManager_.pageDirectory().get(pageId);
  const auto* updatedEntry = metadataManager_.pageDirectory().get(updatedPage.header().pageId);
  if (freeEntry == nullptr || freeEntry->status != PageStatus::InUse ||
      updatedEntry == nullptr || updatedEntry->status != PageStatus::InUse ||
      updatedPage.header().pageType != updatedEntry->pageType) {
    throw std::invalid_argument("Atomic unlink/free requires two allocated pages");
  }
  Page freePage;
  freePage.header().pageId = pageId;
  freePage.header().pageType = PageType::Free;
  auto freeDirectoryEntry = makeDirectoryEntry(freePage, {}, PageStatus::Free);
  auto updatedDirectoryEntry = *updatedEntry;
  std::vector<Page> pages{updatedPage, freePage};
  std::vector<PageDirectoryEntry> entries{std::move(freeDirectoryEntry), std::move(updatedDirectoryEntry)};
  freePageManager_.checkFreeListCapacity(1);
  try {
    freePageManager_.freePageDeferred(pageId);
    metadataManager_.registerPages(std::move(entries), std::move(pages));
  } catch (...) {
    fileManager_.markFailed();
    throw;
  }
  dirtyPages_.erase(pageId);
  dirtyPages_.insert(updatedPage.header().pageId);
}

void PageManager::mutateOwnedPages(const std::string& owner, const std::function<void(OwnedMutation&)>& plan) {
  std::lock_guard lock(mutex_);
  auto operation = fileManager_.operation();
  if (!metadataManager_.tableExists(owner)) throw std::invalid_argument("Storage mutation requires a table owner");
  const auto before = fileManager_.header();
  auto finalCount = before.totalPages;
  std::map<PageId, PageType> allocated;
  const auto owned = [&](PageId id, PageType type) {
    const auto* entry = metadataManager_.pageDirectory().get(id);
    return entry && entry->ownerTable == owner && entry->status == PageStatus::InUse && entry->pageType == type;
  };
  OwnedMutation m{
    .read = [&](PageId id, PageType type) {
      if (!owned(id, type)) throw std::runtime_error("Storage mutation tried to read an unowned page");
      auto p = fileManager_.readPage(id);
      if (p.header().pageId != id || p.header().pageType != type) throw std::runtime_error("Owned page header disagrees with directory");
      return p;
    },
    .allocate = [&](PageType type) {
      if (type != PageType::Index && type != PageType::Overflow) throw std::invalid_argument("Invalid indexed table allocation kind");
      const auto id = freePageManager_.allocatePageDeferred();
      if (id >= kMaxDatabasePages || !allocated.emplace(id, type).second) throw std::length_error("Indexed table allocation exceeds database bounds");
      finalCount = std::max(finalCount, std::uint64_t{id} + 1);
      return id;
    },
    .writes = {}, .frees = {},
  };
  try {
    plan(m);
    std::unordered_set<PageId> ids;
    std::vector<PageDirectoryEntry> entries;
    std::size_t writtenNew = 0;
    for (const auto& page : m.writes) {
      const auto id = page.header().pageId;
      const auto type = page.header().pageType;
      if (!ids.insert(id).second) throw std::logic_error("Duplicate page in indexed table mutation");
      if (const auto it = allocated.find(id); it != allocated.end()) {
        if (type != it->second) throw std::logic_error("Indexed table allocation type mismatch");
        entries.push_back(makeDirectoryEntry(page, owner, PageStatus::InUse));
        ++writtenNew;
      } else if (!owned(id, type)) {
        throw std::logic_error("Indexed table mutation tried to overwrite an unowned page");
      }
    }
    if (writtenNew != allocated.size()) throw std::logic_error("Indexed table mutation left unpublished allocation");
    freePageManager_.checkFreeListCapacity(m.frees.size());
    for (const auto id : m.frees) {
      if (!ids.insert(id).second || allocated.contains(id) ||
          (!owned(id, PageType::Index) && !owned(id, PageType::Overflow))) {
        throw std::logic_error("Indexed table mutation tried to release an invalid page");
      }
      freePageManager_.freePageDeferred(id);
      Page empty;
      empty.header().pageId = id;
      empty.header().pageType = PageType::Free;
      entries.push_back(makeDirectoryEntry(empty, {}, PageStatus::Free));
      m.writes.push_back(std::move(empty));
    }
    if (m.writes.empty()) return;
    metadataManager_.registerPages(std::move(entries), std::move(m.writes), before, finalCount);
    for (const auto& [id, type] : allocated) {
      (void)type;
      freePageManager_.completeDeferredAllocation(id);
    }
    for (const auto id : ids) dirtyPages_.insert(id);
    for (const auto id : m.frees) dirtyPages_.erase(id);
  } catch (...) {
    fileManager_.markFailed();
    throw;
  }
}

void PageManager::commitRecords(const std::string& owner, const Prepare& prepare) {
  commitGroup({{owner, prepare}});
}

void PageManager::commitGroup(const Group& group) {
  std::lock_guard lock(mutex_);
  auto operation = fileManager_.operation();
  const auto before = fileManager_.header();
  auto count = before.totalPages;
  std::vector<Page> writes;
  std::vector<PageId> allocated, freed;
  std::vector<PageDirectoryEntry> entries;
  try {
    std::unordered_map<PageId, std::string> owners;
    for (const auto& [owner, prepare] : group) {
      const auto w = writes.size(), f = freed.size();
      prepare([&] {
        const auto id = freePageManager_.allocatePageDeferred();
        allocated.push_back(id);
        count = std::max(count, std::uint64_t{id} + 1);
        return id;
      }, writes, freed);
      for (auto i = w; i < writes.size(); ++i)
        owners.emplace(writes[i].header().pageId, owner);
      for (auto i = f; i < freed.size(); ++i) owners.emplace(freed[i], owner);
    }
    if (owners.size() != writes.size() + freed.size())
      throw std::logic_error("Duplicate mutation page");
    freePageManager_.checkFreeListCapacity(freed.size());
    const auto existing = [&](PageId id) {
      const auto* entry = metadataManager_.pageDirectory().get(id);
      if (!entry || entry->status != PageStatus::InUse || entry->ownerTable != owners.at(id))
        throw std::runtime_error("Invalid record mutation owner");
      return *entry;
    };
    for (const auto& page : writes) {
      const auto id = page.header().pageId;
      if (std::ranges::find(allocated, id) != allocated.end()) {
        entries.push_back(makeDirectoryEntry(page, owners.at(id), PageStatus::InUse));
      } else {
        const auto info = existing(id);
        if (info.pageType != page.header().pageType) throw std::runtime_error("Record page type changed");
        entries.push_back(info);
      }
    }
    for (const auto id : freed) {
      const auto type = existing(id).pageType;
      if (type != PageType::Overflow && type != PageType::Index)
        throw std::runtime_error("Invalid record page release");
      freePageManager_.freePageDeferred(id);
      auto& page = writes.emplace_back();
      page.header().pageId = id;
      page.header().pageType = PageType::Free;
      entries.push_back(makeDirectoryEntry(page, {}, PageStatus::Free));
    }
    // A tree split can reserve a node before a later heap allocation, yet
    // emit the node last. Extend the file in page order: otherwise a sparse
    // hole is mistaken for a stored before-image by the WAL coordinator.
    const auto order = [&](const Page& page) {
      const auto id = page.header().pageId;
      return id < before.totalPages ? PageId{0} : id;
    };
    if (!std::ranges::is_sorted(writes, {}, order))
      std::ranges::stable_sort(writes, {}, order);
    metadataManager_.registerPages(std::move(entries), std::move(writes), before, count);
    for (auto id : allocated) freePageManager_.completeDeferredAllocation(id);
    for (auto id : freed) dirtyPages_.erase(id);
  } catch (...) {
    fileManager_.markFailed();
    throw;
  }
}

Page PageManager::readPage(PageId pageId) {
  std::lock_guard lock(mutex_);
  auto page = fileManager_.readPage(pageId);
  return page;
}

std::uint64_t PageManager::databasePageCount() const {
  std::lock_guard lock(mutex_);
  return fileManager_.header().totalPages;
}

void PageManager::writePage(const Page& page) {
  std::lock_guard lock(mutex_);
  if (page.header().pageId < kFirstUserPageId) {
    throw std::runtime_error("Reserved pages must be managed by their owning subsystem");
  }
  const auto* existing = metadataManager_.pageDirectory().get(page.header().pageId);
  if (existing == nullptr || existing->status != PageStatus::InUse || existing->pageType != page.header().pageType || page.header().pageType == PageType::Free ||
      (page.header().pageType != PageType::Table && page.header().pageType != PageType::Index &&
       page.header().pageType != PageType::Overflow)) {
    throw std::invalid_argument("Page must be allocated and have a user data page type before writing");
  }
  const auto owner = existing->ownerTable;
  const auto timestamp = existing->creationTimestampUnixNs;
  auto entry = makeDirectoryEntry(page, owner, PageStatus::InUse);
  entry.creationTimestampUnixNs = timestamp;
  metadataManager_.registerPage(entry, {page});
  dirtyPages_.insert(page.header().pageId);
}

void PageManager::flushDirtyPages() {
  std::lock_guard lock(mutex_);
  fileManager_.flush();
  dirtyPages_.clear();
}

bool PageManager::validatePage(PageId pageId) {
  std::lock_guard lock(mutex_);
  try {
    (void)fileManager_.readPage(pageId);
    return true;
  } catch (...) {
    return false;
  }
}

bool PageManager::isDirty(PageId pageId) const {
  std::lock_guard lock(mutex_);
  return dirtyPages_.contains(pageId);
}

std::optional<PageDirectoryEntry> PageManager::pageInfo(PageId pageId) const {
  std::lock_guard lock(mutex_);
  if (const auto* entry = metadataManager_.pageDirectory().get(pageId)) {
    return *entry;
  }
  return std::nullopt;
}

PageDirectoryEntry PageManager::makeDirectoryEntry(const Page& page, std::string owner, PageStatus status) const {
  return PageDirectoryEntry{
    .pageId = page.header().pageId,
    .pageType = page.header().pageType,
    .ownerTable = std::move(owner),
    .creationTimestampUnixNs = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()),
    .status = status,
  };
}

} // namespace zenthrildb
