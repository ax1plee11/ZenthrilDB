#include "core/BufferManager.hpp"

#include <iterator>
#include <stdexcept>
#include <utility>

namespace zenthrildb {

BufferManager::BufferManager(FileManager& fileManager, std::size_t capacityPages)
  : fileManager_(fileManager), capacityPages_(capacityPages) {
  if (capacityPages_ == 0) {
    throw std::invalid_argument("Buffer capacity must be greater than zero");
  }
  ownership_ = fileManager_.ownership();
  ownership_->claimBuffer();
}

BufferManager::~BufferManager() { ownership_->releaseBuffer(); }

Page& BufferManager::pin(PageId pageId) {
  auto operation = fileManager_.operation();
  std::lock_guard lock(mutex_);
  ensureUsable();
  if (auto it = cache_.find(pageId); it != cache_.end()) {
    validateEntry(it->second);
    ++it->second.pinCount;
    lru_.splice(lru_.begin(), lru_, it->second.lruPosition);
    return it->second.page;
  }

  evictIfNeeded();
  auto page = fileManager_.readPage(pageId);
  const auto baseImage = page.serialize();
  lru_.push_front(pageId);
  auto lruPosition = lru_.begin();
  auto [it, inserted] = cache_.emplace(pageId, CacheEntry{std::move(page), baseImage, false, 1, lruPosition});
  if (!inserted) {
    throw std::runtime_error("Unexpected buffer cache collision");
  }
  return it->second.page;
}

BufferPageGuard BufferManager::pinGuard(PageId pageId) {
  auto& page = pin(pageId);
  return BufferPageGuard(*this, pageId, page);
}

void BufferManager::markDirty(PageId pageId) {
  auto operation = fileManager_.operation();
  std::lock_guard lock(mutex_);
  ensureUsable();
  if (fileManager_.walIdentity()) {
    failed_ = true;
    throw std::logic_error("Bound database cache writes must use the WAL mutation coordinator");
  }
  auto it = cache_.find(pageId);
  if (it == cache_.end()) {
    throw std::runtime_error("Cannot mark missing page dirty");
  }
  it->second.dirty = true;
}

void BufferManager::unpin(PageId pageId) {
  std::lock_guard lock(mutex_);
  auto it = cache_.find(pageId);
  if (it == cache_.end()) {
    return;
  }
  if (it->second.pinCount > 0) {
    --it->second.pinCount;
  }
}

void BufferManager::flushAll() {
  auto operation = fileManager_.operation();
  std::lock_guard lock(mutex_);
  ensureUsable();
  for (auto& [id, entry] : cache_) validateEntry(entry);
  try {
  for (auto& [pageId, entry] : cache_) {
    if (entry.dirty) {
      fileManager_.writePage(entry.page);
      entry.baseImage = entry.page.serialize();
      entry.dirty = false;
    }
  }
  fileManager_.flush();
  } catch (...) { failed_ = true; fileManager_.markFailed(); throw; }
}

void BufferManager::ensureUsable() const {
  if (failed_) throw std::logic_error("Buffer cache must be discarded after a failed operation");
}

void BufferManager::validateEntry(CacheEntry& entry) {
  auto current = fileManager_.readPage(entry.page.header().pageId);
  const auto image = current.serialize();
  if (image == entry.baseImage) return;
  if (entry.dirty || entry.pinCount != 0) {
    failed_ = true;
    throw std::logic_error("Cached page changed on disk; refusing a stale page write");
  }
  entry.page = std::move(current);
  entry.baseImage = image;
}

void BufferManager::evictIfNeeded() {
  if (cache_.size() < capacityPages_) {
    return;
  }

  // pin() promotes pages to the front. Evict the oldest unpinned entry.
  for (auto it = lru_.rbegin(); it != lru_.rend(); ++it) {
    auto cacheIt = cache_.find(*it);
    if (cacheIt != cache_.end() && cacheIt->second.pinCount == 0) {
      validateEntry(cacheIt->second);
      if (cacheIt->second.dirty) {
        try { fileManager_.writePage(cacheIt->second.page); }
        catch (...) { failed_ = true; fileManager_.markFailed(); throw; }
      }
      lru_.erase(cacheIt->second.lruPosition);
      cache_.erase(cacheIt);
      return;
    }
  }

  throw std::runtime_error("No evictable pages in buffer");
}

BufferPageGuard::BufferPageGuard(BufferManager& bufferManager, PageId pageId, Page& page) noexcept
  : bufferManager_(&bufferManager), pageId_(pageId), page_(&page) {}

BufferPageGuard::~BufferPageGuard() {
  release();
}

BufferPageGuard::BufferPageGuard(BufferPageGuard&& other) noexcept
  : bufferManager_(other.bufferManager_), pageId_(other.pageId_), page_(other.page_) {
  other.bufferManager_ = nullptr;
  other.page_ = nullptr;
  other.pageId_ = 0;
}

BufferPageGuard& BufferPageGuard::operator=(BufferPageGuard&& other) noexcept {
  if (this != &other) {
    release();
    bufferManager_ = other.bufferManager_;
    pageId_ = other.pageId_;
    page_ = other.page_;
    other.bufferManager_ = nullptr;
    other.page_ = nullptr;
    other.pageId_ = 0;
  }
  return *this;
}

Page& BufferPageGuard::page() {
  if (!valid()) {
    throw std::runtime_error("Invalid buffer page guard");
  }
  return *page_;
}

const Page& BufferPageGuard::page() const {
  if (!valid()) {
    throw std::runtime_error("Invalid buffer page guard");
  }
  return *page_;
}

void BufferPageGuard::markDirty() {
  if (!valid()) {
    throw std::runtime_error("Invalid buffer page guard");
  }
  bufferManager_->markDirty(pageId_);
}

void BufferPageGuard::release() noexcept {
  if (bufferManager_ != nullptr) {
    bufferManager_->unpin(pageId_);
    bufferManager_ = nullptr;
    page_ = nullptr;
    pageId_ = 0;
  }
}

} // namespace zenthrildb
