#pragma once

#include "core/Types.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace zenthrildb {

// Two levels suffice for the database page limit. Each separator is the
// first key of its right child, so redistributing entries updates it implicitly.
class BPlusTreeIndex final {
public:
  struct Entry {
    std::string key;
    PageId page;
  };

  static constexpr std::size_t kLeafCapacity = 192;

  explicit BPlusTreeIndex(std::vector<Entry> entries, std::size_t fanout = kLeafCapacity)
      : capacity_(fanout) {
    if (fanout < 3) throw std::invalid_argument("Index fanout must be at least three");
    std::ranges::sort(entries, {}, &Entry::key);
    const auto count = entries.empty() ? 1 : 1 + (entries.size() - 1) / fanout;
    auto first = entries.begin();
    for (std::size_t i = 0; i < count; ++i) {
      auto& leaf = leaves_.emplace_back();
      const auto size = entries.size() / count + (i < entries.size() % count);
      const auto last = first + size;
      for (; first != last; ++first) {
        validateEntry(*first);
        if (!leaf.rows.empty() && leaf.rows.back().key == first->key)
          throw std::invalid_argument("Duplicate heap key");
        if (leaf.rows.empty() && i && leaves_[i - 1].rows.back().key == first->key)
          throw std::invalid_argument("Duplicate heap key");
        leaf.rows.push_back(std::move(*first));
      }
    }
  }

  [[nodiscard]] std::optional<PageId> find(std::string_view key) const {
    const auto& rows = leaves_[locate(key)].rows;
    const auto it = std::ranges::lower_bound(rows, key, {}, &Entry::key);
    if (it == rows.end() || it->key != key) return std::nullopt;
    return it->page;
  }

  void insert(Entry entry) {
    validateEntry(entry);
    const auto pos = locate(entry.key);
    auto& leaf = leaves_[pos];
    auto& rows = leaf.rows;
    const auto it = std::ranges::lower_bound(rows, entry.key, {}, &Entry::key);
    if (it != rows.end() && it->key == entry.key) throw std::invalid_argument("Duplicate heap key");
    rows.insert(it, std::move(entry));
    leaf.dirty = true;
    if (rows.size() > capacity_) {
      Leaf right;
      const auto mid = rows.begin() + rows.size() / 2;
      right.rows.assign(std::make_move_iterator(mid), std::make_move_iterator(rows.end()));
      rows.erase(mid, rows.end());
      leaves_.insert(leaves_.begin() + pos + 1, std::move(right));
    }
  }

  bool erase(std::string_view key) {
    const auto pos = locate(key);
    auto& leaf = leaves_[pos];
    const auto it = std::ranges::lower_bound(leaf.rows, key, {}, &Entry::key);
    if (it == leaf.rows.end() || it->key != key) return false;
    leaf.rows.erase(it);
    leaf.dirty = true;
    if (leaves_.size() == 1 || leaf.rows.size() >= capacity_ / 2) return true;

    const auto leftPos = pos == 0 ? 0 : pos - 1;
    auto& left = leaves_[leftPos];
    auto& right = leaves_[leftPos + 1];
    left.dirty = right.dirty = true;
    if (left.rows.size() + right.rows.size() <= capacity_) {
      left.rows.insert(left.rows.end(), std::make_move_iterator(right.rows.begin()),
                       std::make_move_iterator(right.rows.end()));
      if (right.id) retired_.push_back(right.id);
      leaves_.erase(leaves_.begin() + leftPos + 1);
    } else if (pos == 0) {
      left.rows.push_back(std::move(right.rows.front()));
      right.rows.erase(right.rows.begin());
    } else {
      right.rows.insert(right.rows.begin(), std::move(left.rows.back()));
      left.rows.pop_back();
    }
    return true;
  }

  [[nodiscard]] std::vector<Entry> range(std::string_view low, std::string_view high) const {
    std::vector<Entry> result;
    if (low >= high) return result;
    for (auto i = locate(low); i < leaves_.size(); ++i) {
      for (const auto& entry : leaves_[i].rows) {
        if (entry.key >= high) return result;
        if (entry.key >= low) result.push_back(entry);
      }
    }
    return result;
  }

private:
  friend class RecordManager;
  struct Leaf {
    PageId id{};
    std::vector<Entry> rows;
    bool dirty{true};
    // Until first use, rows contains only the validated routing key.
    std::optional<std::uint32_t> deferredChecksum;
  };

  static void validateEntry(const Entry& entry) {
    if (entry.key.empty() || entry.page < kFirstUserPageId)
      throw std::invalid_argument("Invalid heap index entry");
  }

  std::size_t locate(std::string_view key) const {
    const auto next = std::upper_bound(leaves_.begin() + 1, leaves_.end(), key,
        [](std::string_view k, const Leaf& leaf) { return k < leaf.rows.front().key; });
    return static_cast<std::size_t>(next - leaves_.begin() - 1);
  }

  std::size_t capacity_;
  std::vector<Leaf> leaves_;
  std::vector<PageId> retired_;
};

} // namespace zenthrildb
