#include "core/RecordManager.hpp"

#include "core/BPlusTree.hpp"
#include "core/MetadataManager.hpp"
#include "storage/BinaryIO.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <unordered_map>

namespace zenthrildb {
namespace {
constexpr std::uint32_t kIndexedMagic = 0x32544252; // RBT2
constexpr std::uint32_t kRecordMagic = 0x31434552; // REC1
constexpr std::uint32_t kRecordVersion = 1;
constexpr std::size_t kIndexedSize = 12;
constexpr std::size_t kHeapHeader = 24;

template<class T> T at(std::span<const Byte> bytes, std::size_t offset) {
  return binary::readLittleEndian<T>(bytes, offset);
}
template<class T> void write(std::span<Byte> bytes, std::size_t offset, T value) {
  binary::writeLittleEndian<T>(bytes, offset, value);
}

PageId indexRoot(const Page& root) {
  if (root.header().usedBytes != kIndexedSize || root.header().pageType != PageType::Table ||
      root.header().version != Page::kFormatVersionV2 || at<std::uint32_t>(root.payload(), 0) != kIndexedMagic) {
    throw std::runtime_error("Invalid indexed table root");
  }
  const auto id = at<PageId>(root.payload(), 8);
  if (!id) throw std::runtime_error("Indexed table root is missing its B+Tree");
  return id;
}

void setIndexedRoot(Page& root, PageId heapHead, PageId index) {
  root.header().version = Page::kFormatVersionV2;
  root.header().usedBytes = kIndexedSize;
  write<std::uint32_t>(root.payload(), 0, kIndexedMagic);
  write<PageId>(root.payload(), 4, heapHead);
  write<PageId>(root.payload(), 8, index);
}

Page makeRecord(std::string_view key, std::span<const Byte> value, PageId next) {
  Page record;
  record.header().version = Page::kFormatVersionV2;
  record.header().pageType = PageType::Overflow;
  auto bytes = record.payload();
  write<std::uint32_t>(bytes, 0, kRecordMagic);
  write<PageId>(bytes, 4, next);
  write<std::uint32_t>(bytes, 8, kRecordVersion);
  write<std::uint32_t>(bytes, 12, static_cast<std::uint32_t>(key.size()));
  write<std::uint32_t>(bytes, 16, static_cast<std::uint32_t>(value.size()));
  write<std::uint32_t>(bytes, 20, 0);
  std::memcpy(bytes.data() + kHeapHeader, key.data(), key.size());
  if (!value.empty()) std::memcpy(bytes.data() + kHeapHeader + key.size(), value.data(), value.size());
  record.header().usedBytes = static_cast<std::uint32_t>(kHeapHeader + key.size() + value.size());
  return record;
}

struct HeapView { std::string_view key; std::span<const Byte> value; };
HeapView heapView(const Page& record) {
  const auto used = record.header().usedBytes;
  const auto b = record.payload();
  if (record.header().pageType != PageType::Overflow || used < kHeapHeader || used > b.size() ||
      at<std::uint32_t>(b, 0) != kRecordMagic || at<std::uint32_t>(b, 8) != kRecordVersion ||
      at<std::uint32_t>(b, 20) != 0) throw std::runtime_error("Invalid indexed heap record");
  const auto k = at<std::uint32_t>(b, 12);
  const auto v = at<std::uint32_t>(b, 16);
  if (!k || k > detail::BPlusTree::kMaxKey || std::uint64_t{kHeapHeader} + k + v != used) {
    throw std::runtime_error("Invalid indexed heap record lengths");
  }
  return {{reinterpret_cast<const char*>(b.data() + kHeapHeader), k}, b.subspan(kHeapHeader+k, v)};
}
} // namespace

bool RecordManager::isIndexedRoot(const Page& root) {
  if (root.header().usedBytes < sizeof(std::uint32_t) || at<std::uint32_t>(root.payload(), 0) != kIndexedMagic) return false;
  // Historical compact roots also used RBT2. A single inline entry
  // references the heap head itself, never a separate index page.
  if (root.header().usedBytes != kIndexedSize ||
      at<PageId>(root.payload(), 8) == at<PageId>(root.payload(), 4)) return false;
  (void)indexRoot(root);
  return true;
}

Page RecordManager::readOwned(PageId id, const std::string& table, PageType kind) {
  const auto info = pages_.pageInfo(id);
  if (!info || info->status != PageStatus::InUse || info->ownerTable != table || info->pageType != kind) {
    throw std::runtime_error("Index/heap page belongs to a different allocation or table");
  }
  auto p = pages_.readPage(id);
  if (p.header().pageType != kind || p.header().pageId != id) throw std::runtime_error("Page directory and content disagree");
  return p;
}

bool RecordManager::enableIndex(std::string_view name) {
  std::lock_guard lock(mutex_);
  const auto table = requireTable(name);
  auto root = pages_.readPage(table.rootPageId());
  initializeRoot(root);
  if (isIndexedRoot(root)) return false;
  if (root.header().usedBytes && at<PageId>(root.payload(), 4)) throw std::invalid_argument("Index can only be enabled on an empty table");
  const auto entries = metadata_.pageDirectory().entries();
  if (std::any_of(entries.begin(), entries.end(), [&](const auto& entry) {
        return entry.status == PageStatus::InUse && entry.pageType == PageType::Index &&
               entry.ownerTable == table.name();
      })) {
    throw std::invalid_argument("Table already owns legacy index pages");
  }
  pages_.mutateOwnedPages(table.name(), [&](auto& m) {
    const auto id = m.allocate(PageType::Index);
    setIndexedRoot(root, 0, id);
    m.writes.push_back(std::move(root));
    m.writes.push_back(detail::BPlusTree::emptyLeaf(id));
  });
  return true;
}

void RecordManager::putIndexed(const TableMetadata& table, Page root, std::string_view key, std::span<const Byte> value) {
  detail::BPlusTree::checkKey(key);
  detail::BPlusTree search(indexRoot(root), [&](PageId id) { return readOwned(id, table.name(), PageType::Index); });
  if (const auto id = search.find(key)) {
    const auto previous = readOwned(*id, table.name(), PageType::Overflow);
    if (heapView(previous).key != key) throw std::runtime_error("B+Tree key differs from heap");
    auto record = makeRecord(key, value, at<PageId>(previous.payload(), 4));
    record.header().pageId = *id;
    pages_.writePage(record);
    return;
  }
  pages_.mutateOwnedPages(table.name(), [&](auto& m) {
    const auto recordId = m.allocate(PageType::Overflow);
    auto record = makeRecord(key, value, at<PageId>(root.payload(), 4));
    record.header().pageId = recordId;
    detail::BPlusTree tree(indexRoot(root), [&](PageId id) { return m.read(id, PageType::Index); },
                            [&] { return m.allocate(PageType::Index); });
    tree.insert(std::string(key), recordId);
    setIndexedRoot(root, recordId, tree.root());
    m.writes.push_back(std::move(root));
    m.writes.push_back(std::move(record));
    tree.collect(m.writes, m.frees);
  });
}

std::optional<std::vector<Byte>> RecordManager::getIndexed(const TableMetadata& table, const Page& root, std::string_view key) {
  detail::BPlusTree search(indexRoot(root), [&](PageId id) { return readOwned(id, table.name(), PageType::Index); });
  const auto id = search.find(key);
  if (!id) return std::nullopt;
  const auto page = readOwned(*id, table.name(), PageType::Overflow);
  const auto [stored, value] = heapView(page);
  if (stored != key) throw std::runtime_error("B+Tree key differs from heap");
  return std::vector<Byte>(value.begin(), value.end());
}

bool RecordManager::eraseIndexed(const TableMetadata& table, Page root, std::string_view key) {
  detail::BPlusTree search(indexRoot(root), [&](PageId id) { return readOwned(id, table.name(), PageType::Index); });
  const auto id = search.find(key);
  if (!id) return false;
  auto chain = readChain(table);
  const auto it = std::find_if(chain.begin(), chain.end(), [&](const Page& p) { return p.header().pageId == *id; });
  if (it == chain.end() || heapView(*it).key != key) throw std::runtime_error("B+Tree key is not in the heap chain");
  const auto first = it == chain.begin();
  const auto next = at<PageId>(it->payload(), 4);
  pages_.mutateOwnedPages(table.name(), [&](auto& m) {
    detail::BPlusTree tree(indexRoot(root), [&](PageId node) { return m.read(node, PageType::Index); });
    if (!tree.erase(key)) throw std::logic_error("B+Tree key disappeared during mutation");
    setIndexedRoot(root, first ? next : at<PageId>(root.payload(), 4), tree.root());
    m.writes.push_back(std::move(root));
    if (!first) {
      auto parent = *std::prev(it);
      write<PageId>(parent.payload(), 4, next);
      m.writes.push_back(std::move(parent));
    }
    m.frees.push_back(*id);
    tree.collect(m.writes, m.frees);
  });
  return true;
}

std::vector<std::pair<std::string, std::vector<Byte>>> RecordManager::rangeIndexed(
    std::string_view name, std::optional<std::string_view> low, std::optional<std::string_view> high,
    std::size_t limit) {
  if (limit > 1000) throw std::invalid_argument("B+Tree range limit exceeds 1000");
  std::lock_guard lock(mutex_);
  const auto table = requireTable(name);
  const auto root = pages_.readPage(table.rootPageId());
  if (!isIndexedRoot(root)) throw std::invalid_argument("Table does not have a B+Tree index");
  detail::BPlusTree tree(indexRoot(root), [&](PageId id) { return readOwned(id, table.name(), PageType::Index); });
  std::vector<std::pair<std::string, std::vector<Byte>>> result;
  for (auto& [key, id] : tree.range(low, high, limit)) {
    const auto page = readOwned(id, table.name(), PageType::Overflow);
    const auto [stored, value] = heapView(page);
    if (stored != key) throw std::runtime_error("B+Tree key differs from heap");
    result.emplace_back(std::move(key), std::vector<Byte>(value.begin(), value.end()));
  }
  return result;
}

void RecordManager::validateIndex(const TableMetadata& table, const Page& root,
                                  const std::vector<Page>& heap, std::unordered_set<PageId>& visited) {
  detail::BPlusTree tree(indexRoot(root), [&](PageId id) { return readOwned(id, table.name(), PageType::Index); });
  const auto ordered = tree.validate(visited);
  if (ordered.size() != heap.size()) throw std::runtime_error("B+Tree and heap record counts disagree");
  std::unordered_map<std::string_view, PageId> byKey;
  for (const auto& page : heap) {
    if (!byKey.emplace(heapView(page).key, page.header().pageId).second) throw std::runtime_error("Duplicate indexed heap key");
  }
  for (const auto& [key, id] : ordered) {
    const auto at = byKey.find(key);
    if (at == byKey.end() || at->second != id) throw std::runtime_error("B+Tree entry does not match an owned heap page");
  }
}

} // namespace zenthrildb
