#pragma once

#include "core/PageManager.hpp"
#include "core/BPlusTreeIndex.hpp"

#include <mutex>
#include <map>
#include <atomic>
#include <unordered_set>
#include <set>
#include "lock/LockManager.hpp"
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <unordered_map>
#include <vector>

namespace zenthrildb {

class MetadataManager;

// Durable heap records stored as a linked list of checksummed pages.
class RecordManager final {
public:
  RecordManager(PageManager& pages, MetadataManager& metadata, std::recursive_mutex& runtimeMutex);

  [[nodiscard]] TableMetadata createTable(std::string_view table);
  [[nodiscard]] bool renameTable(std::string_view currentName, std::string_view newName);
  [[nodiscard]] bool dropTable(std::string_view table);
  void put(std::string_view table, std::string_view key, std::span<const Byte> value);
  [[nodiscard]] std::optional<std::vector<Byte>> get(std::string_view table, std::string_view key);
  // One serialized read. Missing keys retain their positions.
  [[nodiscard]] std::vector<std::optional<std::vector<Byte>>> getMany(
      std::string_view table, std::span<const std::string_view> keys);
  [[nodiscard]] bool erase(std::string_view table, std::string_view key);
  [[nodiscard]] std::vector<std::pair<std::string, std::vector<Byte>>> scan(std::string_view table);
  [[nodiscard]] bool enableIndex(std::string_view table);
  [[nodiscard]] std::vector<std::pair<std::string, std::vector<Byte>>> rangeIndexed(
    std::string_view table, std::optional<std::string_view> low, std::optional<std::string_view> high,
    std::size_t limit);
  [[nodiscard]] bool enableCompactIndex(std::string_view table);
  void validate();

  class SnapshotTransaction;
  class WriteTransaction final {
    friend class SnapshotTransaction;
    friend class RecordManager;
    RecordManager& owner_;
    std::string table_;
    std::uint64_t generation_;
    bool active_{true};
    std::map<std::string, std::optional<std::vector<Byte>>> changes_;
    WriteTransaction(RecordManager& owner, std::string table, std::uint64_t generation)
      : owner_(owner), table_(std::move(table)), generation_(generation) {}
    void check(std::string_view key) const;
  public:
    WriteTransaction(const WriteTransaction&) = delete;
    WriteTransaction& operator=(const WriteTransaction&) = delete;
    void put(std::string_view key, std::span<const Byte> value);
    void erase(std::string_view key);
    void rollback() noexcept { changes_.clear(); active_ = false; }
    void commit();
  };
  [[nodiscard]] WriteTransaction begin(std::string_view table);

  class SnapshotTransaction final {
    friend class RecordManager;
    struct Budget {
      std::size_t remaining;
      bool exhausted{};
    };
    struct View {
      std::shared_ptr<Budget> budget;
      bool scanned{};
      void remember(std::string_view key, const std::shared_ptr<const std::vector<Byte>>& image) {
        if (budget->exhausted || before.contains(key)) return;
        const auto charge = 128u + key.size() + (image ? image->size() : 0u);
        if (charge > budget->remaining) {
          budget->exhausted = true;
          before.clear();
          return;
        }
        before.emplace(key, image);
        budget->remaining -= charge;
      }
      PageId root{};
      bool detached{};
      std::map<std::string, std::shared_ptr<const std::vector<Byte>>, std::less<>> before;
    };
    RecordManager& owner_;
    std::map<std::string, std::shared_ptr<View>, std::less<>> views_;
    mutable std::set<std::pair<std::string, std::string>> reads_;
    std::map<std::string, std::unique_ptr<WriteTransaction>, std::less<>> writes_;
    bool active_{true};
    WriteTransaction& table(std::string_view name) const;
  public:
    SnapshotTransaction(const SnapshotTransaction&) = delete;
    SnapshotTransaction(SnapshotTransaction&&) = delete;
    SnapshotTransaction(RecordManager& owner, std::span<const std::string_view> names,
                        std::size_t historyBytes = 16u * 1024 * 1024);
    [[nodiscard]] std::vector<std::pair<std::string, std::vector<Byte>>> range(
        std::string_view name, std::string_view lower, std::string_view upper) const;
    [[nodiscard]] std::optional<std::vector<Byte>> get(std::string_view name, std::string_view key) const;
    void put(std::string_view name, std::string_view key, std::span<const Byte> value);
    void erase(std::string_view name, std::string_view key);
    void rollback() noexcept;
    void commit();
  };
  [[nodiscard]] SnapshotTransaction beginSnapshot(std::span<const std::string_view> names,
                                                   std::size_t historyBytes = 16u * 1024 * 1024) {
    return SnapshotTransaction(*this, names, historyBytes);
  }

private:
  friend class MetadataManager;
  static bool ownsIndexPages(const Page& root);
  [[nodiscard]] static bool isIndexedRoot(const Page& root);
  [[nodiscard]] Page readOwned(PageId id, const std::string& table, PageType kind);
  void putIndexed(const TableMetadata& table, Page root, std::string_view key, std::span<const Byte> value);
  [[nodiscard]] std::optional<std::vector<Byte>> getIndexed(const TableMetadata& table, const Page& root, std::string_view key);
  [[nodiscard]] bool eraseIndexed(const TableMetadata& table, Page root, std::string_view key);
  void validateIndex(const TableMetadata& table, const Page& root, const std::vector<Page>& heap,
                     std::unordered_set<PageId>& visited);

  using View = SnapshotTransaction::View;
  std::map<std::string, std::vector<std::weak_ptr<View>>, std::less<>> activeViews_;
  LockManager snapshotLocks_;
  std::atomic<std::uint64_t> nextLockId_{1};
  void preserve(std::string_view table, std::string_view key);
  void detach(std::string_view table);
  void prepareTable(WriteTransaction& tx, PageManager::Group& group);
  void apply(WriteTransaction& tx);
  struct LocatedRecord { Page page; std::uint32_t valueOffset; std::uint32_t valueSize; };
  [[nodiscard]] std::optional<LocatedRecord> find(const TableMetadata& table, std::string_view key);
  [[nodiscard]] std::vector<Page> readChain(const TableMetadata& table);
  [[nodiscard]] TableMetadata requireTable(std::string_view table) const;
  void initializeRoot(Page& root) const;
  struct TableIndex {
    BPlusTreeIndex tree{{}};
    std::unordered_map<PageId, PageId> previous;
  };
  TableIndex loadIndex(const TableMetadata& table, const std::vector<Page>& chain);
  void ensureLeaf(const TableMetadata& table, BPlusTreeIndex::Leaf& leaf);
  void storeIndex(BPlusTreeIndex& tree, Page& root, const PageManager::Reserve& reserve,
                  std::vector<Page>& writes, std::vector<PageId>& freed);
  void validateRecord(const TableMetadata& table, const Page& page) const;

  PageManager& pages_;
  MetadataManager& metadata_;
  std::recursive_mutex& mutex_;
  std::uint64_t indexedGeneration_{};
  std::unordered_map<PageId, TableIndex> indexes_;
};

} // namespace zenthrildb
