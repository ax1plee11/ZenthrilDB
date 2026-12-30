#include "core/RecordManager.hpp"

#include "core/MetadataManager.hpp"
#include "core/BPlusTree.hpp"
#include "storage/BinaryIO.hpp"
#include "storage/StorageLimits.hpp"
#include "storage/IoFaultInjector.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace zenthrildb {
namespace {

constexpr std::uint32_t kRootMagic = 0x31544252; // RBT1
constexpr std::uint32_t kLegacyInline = 0x32544252; // local RBT2
constexpr std::uint32_t kInlineIndex = 0x34544252; // RBT4
constexpr std::uint32_t kBranchIndex = 0x33544252; // RBT3
constexpr std::uint32_t kLeafMagic = 0x31465042; // BPF1
constexpr std::uint32_t kRecordMagic = 0x31434552; // REC1
constexpr std::uint32_t kRecordFormatVersion = 1;
constexpr std::uint32_t kTombstone = 1;
constexpr std::size_t kRootHeaderSize = 8;
constexpr std::size_t kRecordHeaderSize = 24;

template<typename T>
T readAt(std::span<const Byte> bytes, std::size_t offset) {
  return binary::readLittleEndian<T>(bytes, offset);
}

template<typename T>
void writeAt(std::span<Byte> bytes, std::size_t offset, T value) {
  binary::writeLittleEndian<T>(bytes, offset, value);
}

Page makeRecord(PageId head, std::string_view key, std::span<const Byte> value) {
  Page recordPage;
  recordPage.header().version = Page::kFormatVersionV2;
  recordPage.header().pageType = PageType::Overflow;
  auto payload = recordPage.payload();
  std::size_t offset = 0;
  binary::writeLittleEndian<std::uint32_t>(payload, offset, kRecordMagic);
  binary::writeLittleEndian<PageId>(payload, offset, head);
  binary::writeLittleEndian<std::uint32_t>(payload, offset, kRecordFormatVersion);
  binary::writeLittleEndian<std::uint32_t>(payload, offset, static_cast<std::uint32_t>(key.size()));
  binary::writeLittleEndian<std::uint32_t>(payload, offset, static_cast<std::uint32_t>(value.size()));
  binary::writeLittleEndian<std::uint32_t>(payload, offset, 0);
  std::memcpy(payload.data() + offset, key.data(), key.size());
  offset += key.size();
  if (!value.empty()) std::memcpy(payload.data() + offset, value.data(), value.size());
  offset += value.size();
  recordPage.header().usedBytes = static_cast<std::uint32_t>(offset);
  return recordPage;
}

} // namespace

RecordManager::RecordManager(PageManager& pages, MetadataManager& metadata, std::recursive_mutex& runtimeMutex)
  : pages_(pages), metadata_(metadata), mutex_(runtimeMutex) {}

TableMetadata RecordManager::createTable(std::string_view table) {
  if (table.empty()) throw std::invalid_argument("Table name cannot be empty");
  std::lock_guard lock(mutex_);
  return metadata_.createTable(std::string(table));
}

bool RecordManager::renameTable(std::string_view currentName, std::string_view newName) {
  if (newName.empty()) throw std::invalid_argument("Table name cannot be empty");
  std::lock_guard lock(mutex_);
  if (currentName != newName && metadata_.getTable(std::string(currentName)) &&
      !metadata_.getTable(std::string(newName))) detach(currentName);
  return metadata_.renameTable(std::string(currentName), std::string(newName));
}

bool RecordManager::dropTable(std::string_view table) {
  std::lock_guard lock(mutex_);
  detach(table);
  return metadata_.deleteTable(std::string(table));
}

bool RecordManager::ownsIndexPages(const Page& root) {
  if (!root.header().usedBytes) return false;
  const auto magic = readAt<std::uint32_t>(root.payload(), 0);
  return magic == kLegacyInline || magic == kInlineIndex || magic == kBranchIndex;
}

bool RecordManager::enableCompactIndex(std::string_view name) {
  std::lock_guard lock(mutex_);
  const auto table = requireTable(name);
  auto root = pages_.readPage(table.rootPageId());
  initializeRoot(root);
  if (isIndexedRoot(root)) throw std::invalid_argument("Table already uses the primary B+Tree");
  if (ownsIndexPages(root)) return false;
  if (root.header().usedBytes && readAt<PageId>(root.payload(), 4))
    throw std::invalid_argument("Compact index requires an empty table");
  for (const auto& entry : metadata_.pageDirectory().entries()) {
    if (entry.status == PageStatus::InUse && entry.pageType == PageType::Index && entry.ownerTable == name)
      throw std::invalid_argument("Table already owns legacy index pages");
  }
  root.header().version = Page::kFormatVersionV2;
  root.header().usedBytes = kRootHeaderSize;
  writeAt<std::uint32_t>(root.payload(), 0, kInlineIndex);
  writeAt<PageId>(root.payload(), 4, 0);
  pages_.writePage(root);
  return true;
}

void RecordManager::put(std::string_view tableName, std::string_view key, std::span<const Byte> value) {
  if (key.empty()) throw std::invalid_argument("Record key cannot be empty");
  if (key.size() > std::numeric_limits<std::uint32_t>::max() || value.size() > std::numeric_limits<std::uint32_t>::max()) {
    throw std::length_error("Record key or value is too large");
  }
  if (kRecordHeaderSize + key.size() + value.size() > Page::kV2PayloadSize) {
    throw std::length_error("Record does not fit in one page");
  }
  std::lock_guard lock(mutex_);
  const auto table = requireTable(tableName);
  preserve(tableName, key);
  auto root = pages_.readPage(table.rootPageId());
  initializeRoot(root);

  if (isIndexedRoot(root)) { putIndexed(table, std::move(root), key, value); return; }
  if (auto existing = find(table, key)) {
    auto payload = existing->page.payload();
    if (!value.empty()) std::memcpy(payload.data() + existing->valueOffset, value.data(), value.size());
    writeAt<std::uint32_t>(payload, 16, static_cast<std::uint32_t>(value.size()));
    writeAt<std::uint32_t>(payload, 20, 0);
    const auto used = existing->valueOffset + value.size();
    // REC1 owns the whole payload. Also clear stale padding left by older writers.
    auto padding = payload.subspan(used);
    std::fill(padding.begin(), padding.end(), Byte{0});
    existing->page.header().usedBytes = static_cast<std::uint32_t>(used);
    pages_.writePage(existing->page);
    // Value-only updates leave the key, page ID and chain links intact.
    indexedGeneration_ = pages_.fileManager_.pageGeneration();
    return;
  }

  const auto head = root.header().usedBytes == 0 ? PageId{0} : readAt<PageId>(root.payload(), 4);
  auto recordPage = makeRecord(head, key, value);
  auto& index = indexes_.at(table.rootPageId());
  pages_.commitRecords(table.name(), [&](const auto& reserve, auto& writes, auto& freed) {
    const auto id = reserve();
    recordPage.header().pageId = id;
    writes.push_back(std::move(recordPage));
    index.tree.insert({std::string(key), id});
    if (head) index.previous.at(head) = id;
    index.previous.emplace(id, table.rootPageId());
    writeAt<PageId>(root.payload(), 4, id);
    storeIndex(index.tree, root, reserve, writes, freed);
  });
  indexedGeneration_ = pages_.fileManager_.pageGeneration();
}

std::optional<std::vector<Byte>> RecordManager::get(std::string_view tableName, std::string_view key) {
  std::lock_guard lock(mutex_);
  const auto table = requireTable(tableName);
  const auto root = pages_.readPage(table.rootPageId());
  if (isIndexedRoot(root)) return getIndexed(table, root, key);
  auto located = find(table, key);
  if (!located) return std::nullopt;
  const auto payload = located->page.payload();
  const auto value = payload.subspan(located->valueOffset, located->valueSize);
  return std::vector<Byte>(value.begin(), value.end());
}

std::vector<std::optional<std::vector<Byte>>> RecordManager::getMany(
    std::string_view tableName, std::span<const std::string_view> keys) {
  if (keys.size() > 256) throw std::length_error("Read batch exceeds 256 keys");
  std::lock_guard lock(mutex_);
  (void)requireTable(tableName);
  std::vector<std::optional<std::vector<Byte>>> result;
  result.reserve(keys.size());
  for (auto key : keys) result.push_back(get(tableName, key));
  return result;
}

bool RecordManager::erase(std::string_view tableName, std::string_view key) {
  std::lock_guard lock(mutex_);
  const auto table = requireTable(tableName);
  auto root = pages_.readPage(table.rootPageId());
  if (isIndexedRoot(root)) {
    preserve(tableName, key);
    return eraseIndexed(table, std::move(root), key);
  }
  const auto record = find(table, key);
  if (!record) return false;
  preserve(tableName, key);
  auto& index = indexes_.at(table.rootPageId());
  // Rebalancing may touch one sibling. Load it before entering the page
  // manager's non-recursive mutation lock, and only on an actual underflow.
  auto& leaves = index.tree.leaves_;
  const auto pos = index.tree.locate(key);
  if (leaves.size() > 1 && leaves[pos].rows.size() <= index.tree.capacity_ / 2)
    ensureLeaf(table, leaves[pos == 0 ? 1 : pos - 1]);
  const auto id = record->page.header().pageId;
  const auto previous = index.previous.at(id);
  const auto following = readAt<PageId>(record->page.payload(), 4);
  std::optional<Page> predecessor;
  if (previous == table.rootPageId()) {
    writeAt<PageId>(root.payload(), 4, following);
  } else {
    predecessor = pages_.readPage(previous);
    validateRecord(table, *predecessor);
    if (readAt<PageId>(predecessor->payload(), 4) != id) throw std::runtime_error("Broken record link");
    writeAt<PageId>(predecessor->payload(), 4, following);
  }
  pages_.commitRecords(table.name(), [&](const auto& reserve, auto& writes, auto& freed) {
    if (predecessor) writes.push_back(std::move(*predecessor));
    if (!index.tree.erase(key)) throw std::runtime_error("Missing index entry");
    index.previous.erase(id);
    if (following) index.previous.at(following) = previous;
    freed.push_back(id);
    storeIndex(index.tree, root, reserve, writes, freed);
  });
  indexedGeneration_ = pages_.fileManager_.pageGeneration();
  return true;
}

std::vector<std::pair<std::string, std::vector<Byte>>> RecordManager::scan(std::string_view tableName) {
  std::lock_guard lock(mutex_);
  const auto table = requireTable(tableName);
  std::vector<std::pair<std::string, std::vector<Byte>>> result;
  for (const auto& page : readChain(table)) {
    auto payload = page.payload();
    if (readAt<std::uint32_t>(payload, 20) == kTombstone) continue;
    const auto keySize = readAt<std::uint32_t>(payload, 12);
    const auto valueSize = readAt<std::uint32_t>(payload, 16);
    const auto keyStart = kRecordHeaderSize;
    const auto valueStart = keyStart + keySize;
    const auto key = std::string(reinterpret_cast<const char*>(payload.data() + keyStart), keySize);
    const auto valueSpan = payload.subspan(valueStart, valueSize);
    result.emplace_back(key, std::vector<Byte>(valueSpan.begin(), valueSpan.end()));
  }
  return result;
}

void RecordManager::validate() {
  std::lock_guard lock(mutex_);
  const auto generation = pages_.fileManager_.pageGeneration();
  decltype(indexes_) rebuilt;
  std::unordered_set<PageId> reachable;
  std::unordered_set<std::string> indexedOwners;
  for (const auto& name : metadata_.listTables()) {
    const auto table = requireTable(name);
    if (!reachable.insert(table.rootPageId()).second) throw std::runtime_error("Duplicate table root");
    const auto chain = readChain(table);
    const auto root = pages_.readPage(table.rootPageId());
    if (ownsIndexPages(root)) indexedOwners.insert(name);
    if (isIndexedRoot(root)) {
      validateIndex(table, root, chain, reachable);
    } else {
      auto index = loadIndex(table, chain);
      for (const auto& leaf : index.tree.leaves_) {
        if (leaf.id && !reachable.insert(leaf.id).second) throw std::runtime_error("Shared index leaf");
      }
      rebuilt.emplace(table.rootPageId(), std::move(index));
    }
    for (const auto& page : chain) {
      if (!reachable.insert(page.header().pageId).second) throw std::runtime_error("Page belongs to multiple record chains");
    }
  }
  for (const auto& entry : metadata_.pageDirectory().entries()) {
    if (entry.status == PageStatus::InUse && (entry.pageType == PageType::Overflow ||
        (entry.pageType == PageType::Index && indexedOwners.contains(entry.ownerTable))) &&
        (!metadata_.tableExists(entry.ownerTable) || !reachable.contains(entry.pageId))) {
      throw std::runtime_error("Allocated record page is not reachable from its owner table");
    }
  }
  indexes_.swap(rebuilt);
  indexedGeneration_ = generation;
}

std::optional<RecordManager::LocatedRecord> RecordManager::find(const TableMetadata& table, std::string_view key) {
  // Reads and mutations share the runtime mutex. Also observe low-level
  // writes, including page reuse and changes made outside RecordManager.
  const auto generation = pages_.fileManager_.pageGeneration();
  if (generation != indexedGeneration_) {
    indexes_.clear();
    indexedGeneration_ = generation;
  }
  const auto root = table.rootPageId();
  auto index = indexes_.find(root);
  if (index == indexes_.end()) {
    index = indexes_.emplace(root, loadIndex(table, readChain(table))).first;
  }
  auto& tree = index->second.tree;
  ensureLeaf(table, tree.leaves_[tree.locate(key)]);
  const auto id = tree.find(key);
  if (!id) return std::nullopt;
  auto page = pages_.readPage(*id);
  validateRecord(table, page);
  const auto payload = page.payload();
  const auto keySize = readAt<std::uint32_t>(payload, 12);
  const auto valueSize = readAt<std::uint32_t>(payload, 16);
  if (page.header().pageId != *id || readAt<std::uint32_t>(payload, 20) != 0 ||
      keySize != key.size() || std::memcmp(payload.data() + kRecordHeaderSize, key.data(), keySize) != 0) {
    throw std::runtime_error("Index entry does not match the record page");
  }
  return LocatedRecord{std::move(page), static_cast<std::uint32_t>(kRecordHeaderSize + keySize), valueSize};
}

RecordManager::TableIndex RecordManager::loadIndex(const TableMetadata& table, const std::vector<Page>& chain) {
  TableIndex result;
  const auto root = pages_.readPage(table.rootPageId());
  if (!root.header().usedBytes) return result;
  const auto magic = readAt<std::uint32_t>(root.payload(), 0);
  std::unordered_map<PageId, std::string> keys;
  auto previous = table.rootPageId();
  for (const auto& page : chain) {
    const auto id = page.header().pageId;
    result.previous.emplace(id, previous);
    previous = id;
    const auto payload = page.payload();
    if (readAt<std::uint32_t>(payload, 20) == kTombstone) continue;
    const auto size = readAt<std::uint32_t>(payload, 12);
    keys.emplace(id, std::string(reinterpret_cast<const char*>(payload.data() + kRecordHeaderSize), size));
  }
  if (magic == kRootMagic || isIndexedRoot(root)) {
    // Build an in-memory lookup without changing the persistent format.
    std::vector<BPlusTreeIndex::Entry> rows;
    for (auto& [id, key] : keys) rows.push_back({std::move(key), id});
    result.tree = BPlusTreeIndex(std::move(rows));
    return result;
  }

  auto& leaves = result.tree.leaves_;
  leaves.clear();
  std::string last;
  const auto loadLeaf = [&](const Page& page, PageId id) {
    const auto used = page.header().usedBytes;
    if (used < kRootHeaderSize || used > Page::kV2PayloadSize || used % sizeof(PageId) ||
        (used - kRootHeaderSize) / sizeof(PageId) > BPlusTreeIndex::kLeafCapacity ||
        (id && (used - kRootHeaderSize) / sizeof(PageId) < BPlusTreeIndex::kLeafCapacity / 2))
      throw std::runtime_error("Invalid index leaf length");
    auto& leaf = leaves.emplace_back();
    leaf.id = id;
    leaf.dirty = false;
    if (id) leaf.deferredChecksum = page.header().checksum;
    for (auto offset = kRootHeaderSize; offset < used; offset += sizeof(PageId)) {
      const auto record = readAt<PageId>(page.payload(), offset);
      auto key = keys.extract(record);
      if (key.empty() || key.mapped() <= last) throw std::runtime_error("Invalid index order or page reference");
      last = key.mapped();
      if (!id || leaf.rows.empty()) leaf.rows.push_back({std::move(key.mapped()), record});
    }
  };
  if (magic == kInlineIndex || magic == kLegacyInline) {
    loadLeaf(root, 0);
  } else {
    if (root.header().usedBytes < kRootHeaderSize + 2 * sizeof(PageId))
      throw std::runtime_error("Missing index children");
    for (auto offset = kRootHeaderSize; offset < root.header().usedBytes; offset += sizeof(PageId)) {
      const auto id = readAt<PageId>(root.payload(), offset);
      const auto info = pages_.pageInfo(id);
      if (!info || info->status != PageStatus::InUse || info->pageType != PageType::Index ||
          info->ownerTable != table.name()) throw std::runtime_error("Invalid index owner");
      const auto page = pages_.readPage(id);
      if (page.header().pageType != PageType::Index || page.header().pageId != id ||
          readAt<std::uint32_t>(page.payload(), 0) != kLeafMagic ||
          readAt<PageId>(page.payload(), 4) != table.rootPageId())
        throw std::runtime_error("Invalid index leaf identity");
      loadLeaf(page, id);
    }
  }
  if (!keys.empty()) throw std::runtime_error("Index omits live records");
  return result;
}

void RecordManager::ensureLeaf(const TableMetadata& table, BPlusTreeIndex::Leaf& leaf) {
  if (!leaf.deferredChecksum) return;
  IoFaultInjector::failIfArmed(IoFaultPoint::IndexLeafLoad);
  const auto page = pages_.readPage(leaf.id);
  if (page.header().checksum != *leaf.deferredChecksum || page.header().pageType != PageType::Index ||
      page.header().pageId != leaf.id || readAt<PageId>(page.payload(), 4) != table.rootPageId() ||
      readAt<std::uint32_t>(page.payload(), 0) != kLeafMagic)
    throw std::runtime_error("Index leaf changed after validation");

  // Publish only after every referenced record has passed validation. A
  // failed read leaves the separator and checksum available for a retry.
  std::vector<BPlusTreeIndex::Entry> rows;
  for (auto offset = kRootHeaderSize; offset < page.header().usedBytes; offset += sizeof(PageId)) {
    const auto id = readAt<PageId>(page.payload(), offset);
    const auto record = pages_.readPage(id);
    validateRecord(table, record);
    const auto payload = record.payload();
    const auto length = readAt<std::uint32_t>(payload, 12);
    std::string key(reinterpret_cast<const char*>(payload.data() + kRecordHeaderSize), length);
    if (record.header().pageId != id || readAt<std::uint32_t>(payload, 20) != 0 ||
        (rows.empty() ? key != leaf.rows.front().key : key <= rows.back().key))
      throw std::runtime_error("Invalid record in deferred index leaf");
    rows.push_back({std::move(key), id});
  }
  leaf.rows.swap(rows);
  leaf.deferredChecksum.reset();
}

void RecordManager::storeIndex(BPlusTreeIndex& tree, Page& root, const PageManager::Reserve& reserve,
                               std::vector<Page>& writes, std::vector<PageId>& freed) {
  if (!ownsIndexPages(root)) {
    // A plain heap must remain readable by pre-Stage-10 readers.
    writeAt<std::uint32_t>(root.payload(), 0, kRootMagic);
    root.header().usedBytes = kRootHeaderSize;
    writes.push_back(std::move(root));
    return;
  }
  constexpr auto rootSlots = (Page::kV2PayloadSize - kRootHeaderSize) / sizeof(PageId);
  static_assert(rootSlots * (BPlusTreeIndex::kLeafCapacity / 2) >= kMaxDatabasePages);
  const auto append = [](Page& page, PageId id) {
    writeAt<PageId>(page.payload(), page.header().usedBytes, id);
    page.header().usedBytes += sizeof(PageId);
  };
  auto tail = root.payload().subspan(kRootHeaderSize);
  std::fill(tail.begin(), tail.end(), Byte{0});
  const bool inlineLeaf = tree.leaves_.size() == 1;
  writeAt<std::uint32_t>(root.payload(), 0, inlineLeaf ? kInlineIndex : kBranchIndex);
  root.header().usedBytes = kRootHeaderSize;
  freed.insert(freed.end(), tree.retired_.begin(), tree.retired_.end());
  tree.retired_.clear();
  for (auto& leaf : tree.leaves_) {
    if (inlineLeaf) {
      if (leaf.id) freed.push_back(std::exchange(leaf.id, 0));
      for (const auto& row : leaf.rows) append(root, row.page);
    } else {
      if (!leaf.id) leaf.id = reserve();
      append(root, leaf.id);
      if (!leaf.dirty) continue;
      auto& page = writes.emplace_back();
      page.header().pageId = leaf.id;
      page.header().pageType = PageType::Index;
      page.header().version = Page::kFormatVersionV2;
      writeAt<std::uint32_t>(page.payload(), 0, kLeafMagic);
      writeAt<PageId>(page.payload(), 4, root.header().pageId);
      page.header().usedBytes = kRootHeaderSize;
      for (const auto& row : leaf.rows) append(page, row.page);
    }
    leaf.dirty = false;
  }
  writes.push_back(std::move(root));
}

void RecordManager::validateRecord(const TableMetadata& table, const Page& page) const {
  const auto info = pages_.pageInfo(page.header().pageId);
  if (page.header().pageType != PageType::Overflow || !info || info->pageType != PageType::Overflow ||
      info->status != PageStatus::InUse || info->ownerTable != table.name() ||
      page.header().usedBytes < kRecordHeaderSize || page.header().usedBytes > Page::kV2PayloadSize) {
    throw std::runtime_error("Record page has invalid type, owner, or payload length");
  }
  const auto payload = page.payload();
  std::size_t offset = 0;
  if (binary::readLittleEndian<std::uint32_t>(payload, offset) != kRecordMagic) {
    throw std::runtime_error("Record page magic mismatch");
  }
  (void)binary::readLittleEndian<PageId>(payload, offset);
  if (binary::readLittleEndian<std::uint32_t>(payload, offset) != kRecordFormatVersion) {
    throw std::runtime_error("Unsupported record format version");
  }
  const auto keySize = binary::readLittleEndian<std::uint32_t>(payload, offset);
  const auto valueSize = binary::readLittleEndian<std::uint32_t>(payload, offset);
  const auto flags = binary::readLittleEndian<std::uint32_t>(payload, offset);
  if (flags != 0 && flags != kTombstone) throw std::runtime_error("Unsupported record flags");
  if (static_cast<std::uint64_t>(offset) + keySize + valueSize != page.header().usedBytes || keySize == 0) {
    throw std::runtime_error("Record key/value lengths do not match page payload");
  }
}

std::vector<Page> RecordManager::readChain(const TableMetadata& table) {
  auto root = pages_.readPage(table.rootPageId());
  if (root.header().pageType != PageType::Table) throw std::runtime_error("Table root page has an invalid type");
  if (root.header().usedBytes == 0) return {};
  initializeRoot(root);
  std::vector<Page> pages;
  std::unordered_set<PageId> visited;
  std::unordered_set<std::string> liveKeys;
  auto next = readAt<PageId>(root.payload(), 4);
  while (next != 0) {
    if (!visited.insert(next).second || pages.size() >= pages_.databasePageCount()) {
      throw std::runtime_error("Record page chain contains a cycle or exceeds database page count");
    }
    auto page = pages_.readPage(next);
    validateRecord(table, page);
    const auto payload = page.payload();
    const auto following = readAt<PageId>(payload, 4);
    const auto keySize = readAt<std::uint32_t>(payload, 12);
    const auto flags = readAt<std::uint32_t>(payload, 20);
    if (flags == 0) {
      const auto* keyData = reinterpret_cast<const char*>(payload.data() + kRecordHeaderSize);
      const std::string liveKey(keyData, keySize);
      if (!liveKeys.insert(liveKey).second) {
        throw std::runtime_error("Record table contains duplicate live keys");
      }
    }
    pages.push_back(std::move(page));
    next = following;
  }
  return pages;
}

TableMetadata RecordManager::requireTable(std::string_view tableName) const {
  const auto table = metadata_.getTable(std::string(tableName));
  if (!table) throw std::invalid_argument("Table does not exist");
  return *table;
}

void RecordManager::initializeRoot(Page& root) const {
  if (root.header().usedBytes == 0 || isIndexedRoot(root)) return;
  const auto magic = readAt<std::uint32_t>(root.payload(), 0);
  const auto used = root.header().usedBytes;
  if (used < kRootHeaderSize || used > Page::kV2PayloadSize || used % sizeof(PageId) != 0 ||
      (magic != kLegacyInline && magic != kInlineIndex && magic != kBranchIndex && !(magic == kRootMagic && used == kRootHeaderSize))) {
    throw std::runtime_error("Unsupported or corrupt record table root format");
  }
}

RecordManager::WriteTransaction RecordManager::begin(std::string_view table) {
  std::lock_guard lock(mutex_);
  (void)requireTable(table);
  return WriteTransaction(*this, std::string(table), pages_.fileManager_.pageGeneration());
}

void RecordManager::WriteTransaction::check(std::string_view key) const {
  if (!active_) throw std::logic_error("Closed transaction");
  if (key.empty() || key.size() > Page::kV2PayloadSize - kRecordHeaderSize)
    throw std::invalid_argument("Invalid transaction key");
  if (changes_.size() >= 256 && !changes_.contains(std::string(key)))
    throw std::length_error("Transaction exceeds 256 keys");
}

void RecordManager::WriteTransaction::put(std::string_view key, std::span<const Byte> value) {
  check(key);
  if (value.size() > Page::kV2PayloadSize - kRecordHeaderSize - key.size())
    throw std::length_error("Record does not fit in one page");
  changes_.insert_or_assign(std::string(key), std::vector<Byte>(value.begin(), value.end()));
}

void RecordManager::WriteTransaction::erase(std::string_view key) {
  check(key);
  changes_.insert_or_assign(std::string(key), std::nullopt);
}

void RecordManager::WriteTransaction::commit() {
  if (!std::exchange(active_, false)) throw std::logic_error("Closed transaction");
  owner_.apply(*this);
}

void RecordManager::apply(WriteTransaction& tx) {
  std::lock_guard lock(mutex_);
  if (tx.generation_ != pages_.fileManager_.pageGeneration())
    throw std::runtime_error("Write transaction conflict");
  PageManager::Group group;
  prepareTable(tx, group);
  if (!group.empty()) pages_.commitGroup(group);
  indexes_.clear();
}

void RecordManager::prepareTable(WriteTransaction& tx, PageManager::Group& group) {
  if (tx.changes_.empty()) return;
  for (const auto& [key, value] : tx.changes_) preserve(tx.table_, key);
  const auto table = requireTable(tx.table_);
  auto root = pages_.readPage(table.rootPageId());
  initializeRoot(root);
  auto chain = readChain(table);
  // Preload existing B+Tree nodes before entering the non-recursive page lock.
  std::map<PageId, Page> nodes;
  if (isIndexedRoot(root)) {
    for (const auto& [key, _] : tx.changes_) detail::BPlusTree::checkKey(key);
    std::unordered_set<PageId> visited;
    validateIndex(table, root, chain, visited);
    for (auto id : visited) nodes.emplace(id, readOwned(id, table.name(), PageType::Index));
  }
  auto index = loadIndex(table, chain);
  for (auto& leaf : index.tree.leaves_) ensureLeaf(table, leaf);
  std::unordered_map<PageId, const std::optional<std::vector<Byte>>*> edits;
  std::vector<decltype(tx.changes_)::const_iterator> inserts;
  for (auto it = tx.changes_.cbegin(); it != tx.changes_.cend(); ++it) {
    if (auto id = index.tree.find(it->first)) {
      edits.emplace(*id, &it->second);
      if (!it->second) (void)index.tree.erase(it->first);
    } else if (it->second) inserts.push_back(it);
  }
  if (edits.empty() && inserts.empty()) return;
  group.emplace_back(table.name(), [this, root = std::move(root), chain = std::move(chain),
      nodes = std::move(nodes), index = std::move(index), edits = std::move(edits), inserts = std::move(inserts)]
      (const auto& reserve, auto& writes, auto& freed) mutable {
    PageId head{};
    std::optional<detail::BPlusTree> primary;
    if (!nodes.empty()) {
      primary.emplace(readAt<PageId>(root.payload(), 8),
                      [&](PageId id) { return nodes.at(id); }, reserve);
    }
    // Walk backwards so adjacent deletions need only one predecessor image.
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
      auto& page = *it;
      const auto id = page.header().pageId;
      const auto edit = edits.find(id);
      if (edit != edits.end()) {
        const auto& value = *edit->second;
        if (!value) {
          if (primary) {
            const auto length = readAt<std::uint32_t>(page.payload(), 12);
            const auto* key = reinterpret_cast<const char*>(page.payload().data() + kRecordHeaderSize);
            if (!primary->erase(std::string_view(key, length))) throw std::logic_error("Missing primary key");
          }
          freed.push_back(id);
          continue;
        }
        const auto size = readAt<std::uint32_t>(page.payload(), 12);
        const auto* key = reinterpret_cast<const char*>(page.payload().data() + kRecordHeaderSize);
        auto replacement = makeRecord(head, std::string_view(key, size), *value);
        replacement.header().pageId = id;
        writes.push_back(std::move(replacement));
      } else if (readAt<PageId>(page.payload(), 4) != head) {
        writeAt<PageId>(page.payload(), 4, head);
        writes.push_back(std::move(page));
      }
      head = id;
    }
    for (auto it : inserts) {
      auto page = makeRecord(head, it->first, *it->second);
      head = reserve();
      page.header().pageId = head;
      if (primary) primary->insert(it->first, head);
      else index.tree.insert({it->first, head});
      writes.push_back(std::move(page));
    }
    writeAt<PageId>(root.payload(), 4, head);
    if (primary) {
      writeAt<PageId>(root.payload(), 8, primary->root());
      primary->collect(writes, freed);
      writes.push_back(std::move(root));
      return;
    }
    storeIndex(index.tree, root, reserve, writes, freed);
  });
}

// Keep only the first before-image needed by each live reader. A null
// value represents a missing key, distinct from an empty byte vector.
void RecordManager::preserve(std::string_view name, std::string_view key) {
  auto found = activeViews_.find(name);
  if (found == activeViews_.end()) return;
  auto& readers = found->second;
  std::erase_if(readers, [](const auto& weak) { return weak.expired(); });
  if (readers.empty()) {
    activeViews_.erase(found);
    return;
  }
  std::shared_ptr<const std::vector<Byte>> image;
  bool loaded = false;
  for (auto& weak : readers) {
    auto view = weak.lock();
    if (!view || view->budget->exhausted || view->before.contains(key)) continue;
    if (!loaded) {
      auto old = get(name, key);
      if (old) image = std::make_shared<const std::vector<Byte>>(std::move(*old));
      loaded = true;
    }
    view->remember(key, image);
  }
}

void RecordManager::detach(std::string_view name) {
  auto found = activeViews_.find(name);
  if (found == activeViews_.end()) return;
  std::vector<std::shared_ptr<View>> readers;
  for (auto& weak : found->second)
    if (auto view = weak.lock()) readers.push_back(std::move(view));
  if (!readers.empty()) {
    for (auto& [key, value] : scan(name)) {
      auto image = std::make_shared<const std::vector<Byte>>(std::move(value));
      for (auto& view : readers) view->remember(key, image);
    }
    for (auto& view : readers) view->detached = true;
  }
  activeViews_.erase(found);
}

RecordManager::SnapshotTransaction::SnapshotTransaction(
    RecordManager& owner, std::span<const std::string_view> names, std::size_t historyBytes) : owner_(owner) {
  auto budget = std::make_shared<Budget>(Budget{historyBytes});
  if (names.empty() || names.size() > 8) throw std::invalid_argument("Expected 1 to 8 tables");
  std::lock_guard lock(owner.mutex_);
  const auto generation = owner.pages_.fileManager_.pageGeneration();
  std::erase_if(owner.activeViews_, [](auto& item) {
    return std::ranges::all_of(item.second, [](const auto& w) { return w.expired(); });
  });
  for (auto name : names) {
    if (views_.contains(name)) throw std::invalid_argument("Duplicate table");
    const auto metadata = owner.requireTable(name);
    auto view = std::make_shared<View>();
    view->budget = budget;
    view->root = metadata.rootPageId();
    auto& readers = owner.activeViews_[metadata.name()];
    std::erase_if(readers, [](const auto& w) { return w.expired(); });
    readers.push_back(view);
    views_.emplace(name, std::move(view));
    writes_.emplace(name, std::unique_ptr<WriteTransaction>(
        new WriteTransaction(owner, metadata.name(), generation)));
  }
}

RecordManager::WriteTransaction& RecordManager::SnapshotTransaction::table(std::string_view name) const {
  if (!active_) throw std::logic_error("Closed snapshot");
  std::lock_guard lock(owner_.mutex_);
  if (views_.begin()->second->budget->exhausted)
    throw std::length_error("Snapshot history budget exceeded");
  auto it = writes_.find(name);
  if (it == writes_.end()) throw std::invalid_argument("Table outside snapshot");
  return *it->second;
}

std::optional<std::vector<Byte>> RecordManager::SnapshotTransaction::get(
    std::string_view name, std::string_view key) const {
  std::lock_guard snapshotLock(owner_.mutex_);
  const auto& changes = table(name).changes_;
  if (auto it = changes.find(std::string(key)); it != changes.end()) return it->second;
  if (key.empty() || key.size() > Page::kV2PayloadSize - kRecordHeaderSize)
    throw std::invalid_argument("Invalid snapshot key");
  reads_.emplace(name, key);
  const auto& view = *views_.find(name)->second;
  if (auto it = view.before.find(key); it != view.before.end()) {
    if (it->second) return *it->second;
    return std::nullopt;
  }
  if (view.detached) return std::nullopt;
  return owner_.get(name, key);
}

std::vector<std::pair<std::string, std::vector<Byte>>> RecordManager::SnapshotTransaction::range(
    std::string_view name, std::string_view lower, std::string_view upper) const {
  std::lock_guard lock(owner_.mutex_);
  const auto& changes = table(name).changes_;
  if (upper < lower) throw std::invalid_argument("Reversed snapshot range");
  auto& view = *views_.find(name)->second;
  std::map<std::string, std::vector<Byte>> rows;
  if (!view.detached)
    for (auto& [key, value] : owner_.scan(name))
      if (lower <= key && key < upper) rows.emplace(key, std::move(value));
  auto overlay = [&](const auto& values) {
    for (const auto& [key, value] : values) {
      if (key < lower || key >= upper) continue;
      if (value) rows.insert_or_assign(key, *value);
      else rows.erase(key);
    }
  };
  overlay(view.before);
  overlay(changes);
  view.scanned = true;
  return {rows.begin(), rows.end()};
}

void RecordManager::SnapshotTransaction::put(std::string_view name, std::string_view key,
                                              std::span<const Byte> value) {
  table(name).put(key, value);
}

void RecordManager::SnapshotTransaction::erase(std::string_view name, std::string_view key) {
  table(name).erase(key);
}

void RecordManager::SnapshotTransaction::rollback() noexcept {
  active_ = false;
  views_.clear();
  writes_.clear();
}

void RecordManager::SnapshotTransaction::commit() {
  if (!std::exchange(active_, false)) throw std::logic_error("Closed snapshot");
  auto views = std::move(views_);
  auto pending = std::move(writes_);
  std::vector<PageId> roots;
  for (const auto& [name, tx] : pending)
    if (!tx->changes_.empty()) roots.push_back(views.at(name)->root);
  if (roots.empty()) {
    std::lock_guard lock(owner_.mutex_);
    if (views.begin()->second->budget->exhausted)
      throw std::length_error("Snapshot history budget exceeded");
    return;
  }
  // Never wait for a table while holding the runtime mutex.
  std::ranges::sort(roots);
  const TransactionId id{owner_.nextLockId_.fetch_add(1)};
  std::vector<LockGuard> guards;
  for (auto root : roots) {
    auto guard = owner_.snapshotLocks_.acquireGuard(id, LockResourceId::table(root), LockMode::Exclusive);
    if (!guard.valid()) throw std::runtime_error("Snapshot lock timeout");
    guards.push_back(std::move(guard));
  }
  std::lock_guard lock(owner_.mutex_);
  if (views.begin()->second->budget->exhausted)
    throw std::length_error("Snapshot history budget exceeded");
  for (const auto& [name, key] : reads_)
    if (views.at(name)->before.contains(key)) throw std::runtime_error("Snapshot read conflict");
  for (const auto& [name, tx] : pending) {
    const auto& view = *views.at(name);
    if (view.detached) throw std::runtime_error("Snapshot schema conflict");
    if (view.scanned && !view.before.empty()) throw std::runtime_error("Snapshot range conflict");
    for (const auto& [key, value] : tx->changes_)
      if (view.before.contains(key)) throw std::runtime_error("Snapshot write conflict");
  }
  views.clear();
  PageManager::Group group;
  for (auto& [name, tx] : pending) owner_.prepareTable(*tx, group);
  if (!group.empty()) {
    owner_.pages_.commitGroup(group);
    owner_.indexes_.clear();
  }
}

} // namespace zenthrildb
