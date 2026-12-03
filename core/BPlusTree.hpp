#pragma once

#include "storage/Page.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace zenthrildb::detail {

class BPlusTree final {
public:
  using Read = std::function<Page(PageId)>;
  using Allocate = std::function<PageId()>;
  using Entry = std::pair<std::string, PageId>;
  static constexpr std::size_t kMaxKey = 255;

  BPlusTree(PageId root, Read read, Allocate allocate = {});
  static void checkKey(std::string_view key);
  [[nodiscard]] static Page emptyLeaf(PageId id);
  [[nodiscard]] PageId root() const noexcept { return root_; }
  [[nodiscard]] std::optional<PageId> find(std::string_view key);
  [[nodiscard]] std::vector<Entry> range(std::optional<std::string_view> low,
                                        std::optional<std::string_view> high, std::size_t limit);
  void insert(std::string key, PageId value);
  [[nodiscard]] bool erase(std::string_view key);
  [[nodiscard]] std::vector<Entry> validate(std::unordered_set<PageId>& visited);
  void collect(std::vector<Page>& writes, std::vector<PageId>& frees) const;

private:
  struct Node {
    bool leaf{true};
    std::vector<std::string> keys;
    std::vector<PageId> refs;
    PageId next{};
  };
  struct Bounds { std::string first, last; };
  static constexpr std::size_t kMax = 15, kMin = 7, kDepth = 16;

  [[nodiscard]] static bool less(std::string_view a, std::string_view b) noexcept;
  [[nodiscard]] static Node decode(const Page& page);
  [[nodiscard]] static Page encode(PageId id, const Node& n);
  [[nodiscard]] Node& load(PageId id);
  [[nodiscard]] PageId create(Node n);
  void release(PageId id);
  void dirty(PageId id) { changed_.insert(id); }
  [[nodiscard]] PageId leafFor(std::string_view key);
  [[nodiscard]] std::string minKey(PageId id);
  void refresh(Node& n);
  [[nodiscard]] std::optional<PageId> insertAt(PageId id, const std::string& key, PageId value, std::size_t depth);
  [[nodiscard]] bool eraseAt(PageId id, std::string_view key, std::size_t depth);
  void rebalance(Node& parent, std::size_t i);
  [[nodiscard]] Bounds audit(PageId id, std::size_t depth, std::optional<std::size_t>& leafDepth,
                             std::unordered_set<PageId>& visited, std::vector<PageId>& leaves,
                             std::vector<Entry>& result);

  PageId root_;
  Read read_;
  Allocate allocate_;
  std::map<PageId, Node> nodes_;
  std::unordered_set<PageId> changed_;
  std::vector<PageId> released_;
};

} // namespace zenthrildb::detail
