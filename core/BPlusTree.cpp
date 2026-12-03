#include "core/BPlusTree.hpp"

#include "storage/BinaryIO.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <stdexcept>

namespace zenthrildb::detail {
namespace {
constexpr std::uint32_t kMagic = 0x31545042; // BPT1
constexpr std::uint16_t kVersion = 1;
constexpr std::size_t kHeader = 4 + 2 + 2 + 2 + sizeof(PageId);
[[noreturn]] void malformed() { throw std::runtime_error("Invalid B+Tree structure"); }
}

BPlusTree::BPlusTree(PageId root, Read read, Allocate allocate)
  : root_(root), read_(std::move(read)), allocate_(std::move(allocate)) {
  if (!root_) malformed();
}

bool BPlusTree::less(std::string_view a, std::string_view b) noexcept {
  return a.compare(b) < 0; // char_traits<char>::compare is unsigned-byte lexicographic.
}

void BPlusTree::checkKey(std::string_view key) {
  if (key.empty() || key.size() > kMaxKey) throw std::invalid_argument("B+Tree key must contain 1 to 255 bytes");
}

Page BPlusTree::emptyLeaf(PageId id) { return encode(id, Node{}); }

BPlusTree::Node BPlusTree::decode(const Page& page) {
  const auto used = page.header().usedBytes;
  if (page.header().pageType != PageType::Index || page.header().version != Page::kFormatVersionV2 ||
      used < kHeader || used > page.payload().size()) malformed();
  auto bytes = page.payload().first(used);
  std::size_t o = 0;
  if (binary::readLittleEndian<std::uint32_t>(bytes, o) != kMagic ||
      binary::readLittleEndian<std::uint16_t>(bytes, o) != kVersion) malformed();
  const auto kind = binary::readLittleEndian<std::uint16_t>(bytes, o);
  const auto count = binary::readLittleEndian<std::uint16_t>(bytes, o);
  const auto first = binary::readLittleEndian<PageId>(bytes, o);
  if (kind > 1 || count > kMax || (kind == 1 && (!count || !first))) malformed();
  Node n;
  n.leaf = kind == 0;
  if (n.leaf) n.next = first;
  else n.refs.push_back(first);
  for (std::size_t i = 0; i < count; ++i) {
    if (bytes.size() - o < sizeof(std::uint16_t)) malformed();
    const auto len = binary::readLittleEndian<std::uint16_t>(bytes, o);
    if (!len || len > kMaxKey || bytes.size() - o < len + sizeof(PageId)) malformed();
    std::string key(reinterpret_cast<const char*>(bytes.data() + o), len);
    o += len;
    const auto ref = binary::readLittleEndian<PageId>(bytes, o);
    if (!ref || (!n.keys.empty() && !less(n.keys.back(), key))) malformed();
    n.keys.push_back(std::move(key));
    n.refs.push_back(ref);
  }
  if (o != bytes.size()) malformed();
  return n;
}

Page BPlusTree::encode(PageId id, const Node& n) {
  static_assert(kHeader + kMax * (sizeof(std::uint16_t) + kMaxKey + sizeof(PageId)) <= Page::kV2PayloadSize);
  if (!id || n.keys.size() > kMax || n.refs.size() != n.keys.size() + (n.leaf ? 0u : 1u) ||
      (!n.leaf && (n.keys.empty() || n.next))) malformed();
  Page p;
  p.header().pageId = id;
  p.header().pageType = PageType::Index;
  p.header().version = Page::kFormatVersionV2;
  auto bytes = p.payload();
  std::size_t o = 0;
  binary::writeLittleEndian<std::uint32_t>(bytes, o, kMagic);
  binary::writeLittleEndian<std::uint16_t>(bytes, o, kVersion);
  binary::writeLittleEndian<std::uint16_t>(bytes, o, n.leaf ? 0 : 1);
  binary::writeLittleEndian<std::uint16_t>(bytes, o, static_cast<std::uint16_t>(n.keys.size()));
  binary::writeLittleEndian<PageId>(bytes, o, n.leaf ? n.next : n.refs.front());
  for (std::size_t i = 0; i < n.keys.size(); ++i) {
    const auto& key = n.keys[i];
    const auto ref = n.refs[i + (n.leaf ? 0u : 1u)];
    if (key.empty() || key.size() > kMaxKey || !ref || (i && !less(n.keys[i - 1], key))) malformed();
    binary::writeLittleEndian<std::uint16_t>(bytes, o, static_cast<std::uint16_t>(key.size()));
    std::memcpy(bytes.data() + o, key.data(), key.size());
    o += key.size();
    binary::writeLittleEndian<PageId>(bytes, o, ref);
  }
  p.header().usedBytes = static_cast<std::uint32_t>(o);
  return p;
}

BPlusTree::Node& BPlusTree::load(PageId id) {
  if (auto pos = nodes_.find(id); pos != nodes_.end()) return pos->second;
  auto page = read_(id);
  if (page.header().pageId != id) malformed();
  return nodes_.try_emplace(id, decode(page)).first->second;
}

PageId BPlusTree::create(Node n) {
  if (!allocate_) throw std::logic_error("Read-only B+Tree");
  const auto id = allocate_();
  if (!id || !nodes_.try_emplace(id, std::move(n)).second) malformed();
  dirty(id);
  return id;
}

void BPlusTree::release(PageId id) {
  if (!nodes_.erase(id)) malformed();
  changed_.erase(id);
  released_.push_back(id);
}

PageId BPlusTree::leafFor(std::string_view key) {
  auto id = root_;
  for (std::size_t depth = 0; depth < kDepth; ++depth) {
    auto& node = load(id);
    if (node.leaf) return id;
    const auto i = std::upper_bound(node.keys.begin(), node.keys.end(), key, less) - node.keys.begin();
    id = node.refs.at(static_cast<std::size_t>(i));
  }
  malformed();
}

std::optional<PageId> BPlusTree::find(std::string_view key) {
  checkKey(key);
  const auto& n = load(leafFor(key));
  const auto at = std::lower_bound(n.keys.begin(), n.keys.end(), key, less);
  if (at == n.keys.end() || *at != key) return std::nullopt;
  return n.refs[static_cast<std::size_t>(at - n.keys.begin())];
}

std::vector<BPlusTree::Entry> BPlusTree::range(std::optional<std::string_view> low,
                                              std::optional<std::string_view> high, std::size_t limit) {
  if (low) checkKey(*low);
  if (high) checkKey(*high);
  std::vector<Entry> result;
  if (!limit || (low && high && !less(*low, *high))) return result;
  std::unordered_set<PageId> seen;
  auto id = leafFor(low.value_or(std::string_view{}));
  std::optional<std::string> previous;
  while (id && result.size() < limit) {
    if (!seen.insert(id).second) malformed();
    const auto& node = load(id);
    if (!node.leaf || (previous && (node.keys.empty() || !less(*previous, node.keys.front())))) malformed();
    for (std::size_t i = 0; i < node.keys.size() && result.size() < limit; ++i) {
      const auto& key = node.keys[i];
      if (high && !less(key, *high)) return result;
      if (!low || !less(key, *low)) result.emplace_back(key, node.refs[i]);
    }
    if (!node.keys.empty()) previous = node.keys.back();
    else if (node.next) malformed();
    id = node.next;
  }
  return result;
}

std::string BPlusTree::minKey(PageId id) {
  for (std::size_t depth = 0; depth < kDepth; ++depth) {
    const auto& n = load(id);
    if (n.leaf) {
      if (n.keys.empty()) malformed();
      return n.keys.front();
    }
    id = n.refs.front();
  }
  malformed();
}

void BPlusTree::refresh(Node& n) {
  if (n.leaf || n.refs.empty()) malformed();
  n.keys.clear();
  for (auto it = std::next(n.refs.begin()); it != n.refs.end(); ++it) n.keys.push_back(minKey(*it));
}

void BPlusTree::insert(std::string key, PageId value) {
  checkKey(key);
  if (!value) throw std::invalid_argument("B+Tree record reference must not be zero");
  if (const auto right = insertAt(root_, key, value, 0)) {
    Node root;
    root.leaf = false;
    root.refs = {root_, *right};
    refresh(root);
    root_ = create(std::move(root));
  }
}

std::optional<PageId> BPlusTree::insertAt(PageId id, const std::string& key, PageId value, std::size_t depth) {
  if (depth >= kDepth) malformed();
  auto& n = load(id);
  if (n.leaf) {
    const auto at = std::lower_bound(n.keys.begin(), n.keys.end(), key, less);
    if (at != n.keys.end() && *at == key) throw std::invalid_argument("Duplicate B+Tree key");
    const auto i = at - n.keys.begin();
    n.keys.insert(at, key);
    n.refs.insert(n.refs.begin() + i, value);
  } else {
    const auto i = std::upper_bound(n.keys.begin(), n.keys.end(), key, less) - n.keys.begin();
    if (const auto right = insertAt(n.refs[static_cast<std::size_t>(i)], key, value, depth + 1)) {
      n.refs.insert(n.refs.begin() + i + 1, *right);
    }
    refresh(n);
  }
  dirty(id);
  if (n.keys.size() <= kMax) return std::nullopt;
  Node right;
  right.leaf = n.leaf;
  auto midpoint = n.refs.begin() + static_cast<std::ptrdiff_t>(n.refs.size() / 2);
  right.refs.assign(midpoint, n.refs.end());
  n.refs.erase(midpoint, n.refs.end());
  if (n.leaf) {
    auto keysMid = n.keys.begin() + static_cast<std::ptrdiff_t>(n.refs.size());
    right.keys.assign(std::make_move_iterator(keysMid), std::make_move_iterator(n.keys.end()));
    n.keys.erase(keysMid, n.keys.end());
    right.next = n.next;
  } else {
    refresh(n);
    refresh(right);
  }
  const auto newId = create(std::move(right));
  if (n.leaf) n.next = newId;
  return newId;
}

bool BPlusTree::erase(std::string_view key) {
  checkKey(key);
  if (!eraseAt(root_, key, 0)) return false;
  auto& root = load(root_);
  if (!root.leaf && root.refs.size() == 1) {
    const auto old = root_;
    root_ = root.refs.front();
    release(old);
  }
  return true;
}

bool BPlusTree::eraseAt(PageId id, std::string_view key, std::size_t depth) {
  if (depth >= kDepth) malformed();
  auto& n = load(id);
  if (n.leaf) {
    const auto at = std::lower_bound(n.keys.begin(), n.keys.end(), key, less);
    if (at == n.keys.end() || *at != key) return false;
    n.refs.erase(n.refs.begin() + (at - n.keys.begin()));
    n.keys.erase(at);
  } else {
    const auto i = static_cast<std::size_t>(std::upper_bound(n.keys.begin(), n.keys.end(), key, less) - n.keys.begin());
    if (!eraseAt(n.refs[i], key, depth + 1)) return false;
    if (load(n.refs[i]).keys.size() < kMin) rebalance(n, i);
    refresh(n);
  }
  dirty(id);
  return true;
}

void BPlusTree::rebalance(Node& parent, std::size_t i) {
  const auto id = parent.refs.at(i);
  auto& cur = load(id);
  const auto leftId = i ? parent.refs[i - 1] : PageId{};
  const auto rightId = i + 1 < parent.refs.size() ? parent.refs[i + 1] : PageId{};
  auto borrow = [&](PageId from, bool left) {
    if (!from) return false;
    auto& sib = load(from);
    if (sib.leaf != cur.leaf) malformed();
    if (sib.keys.size() <= kMin) return false;
    auto moveOne = [left](auto& src, auto& dst) {
      if (left) { dst.insert(dst.begin(), std::move(src.back())); src.pop_back(); }
      else { dst.push_back(std::move(src.front())); src.erase(src.begin()); }
    };
    moveOne(sib.refs, cur.refs);
    if (cur.leaf) moveOne(sib.keys, cur.keys);
    else { refresh(sib); refresh(cur); }
    dirty(from);
    dirty(id);
    return true;
  };
  if (borrow(leftId, true) || borrow(rightId, false)) return;
  if (!leftId && !rightId) malformed();
  const auto aId = leftId ? leftId : id;
  const auto bId = leftId ? id : rightId;
  auto& a = load(aId);
  auto& b = load(bId);
  if (a.leaf != b.leaf) malformed();
  a.refs.insert(a.refs.end(), b.refs.begin(), b.refs.end());
  if (a.leaf) {
    if (a.next != bId) malformed();
    a.keys.insert(a.keys.end(), std::make_move_iterator(b.keys.begin()), std::make_move_iterator(b.keys.end()));
    a.next = b.next;
  } else refresh(a);
  const auto eraseIndex = leftId ? i : i + 1;
  parent.refs.erase(parent.refs.begin() + static_cast<std::ptrdiff_t>(eraseIndex));
  dirty(aId);
  release(bId);
}

BPlusTree::Bounds BPlusTree::audit(PageId id, std::size_t depth, std::optional<std::size_t>& leafDepth,
                                    std::unordered_set<PageId>& visited, std::vector<PageId>& leaves,
                                    std::vector<Entry>& result) {
  if (depth >= kDepth || !visited.insert(id).second) malformed();
  const auto& n = load(id);
  if (depth && n.keys.size() < kMin) malformed();
  if (n.leaf) {
    if (leafDepth && *leafDepth != depth) malformed();
    leafDepth = depth;
    leaves.push_back(id);
    for (std::size_t i = 0; i < n.keys.size(); ++i) result.emplace_back(n.keys[i], n.refs[i]);
    if (n.keys.empty()) return {};
    return {n.keys.front(), n.keys.back()};
  }
  auto bounds = audit(n.refs.front(), depth + 1, leafDepth, visited, leaves, result);
  for (std::size_t i = 1; i < n.refs.size(); ++i) {
    auto right = audit(n.refs[i], depth + 1, leafDepth, visited, leaves, result);
    if (!less(bounds.last, right.first) || n.keys[i - 1] != right.first) malformed();
    bounds.last = std::move(right.last);
  }
  return bounds;
}

std::vector<BPlusTree::Entry> BPlusTree::validate(std::unordered_set<PageId>& visited) {
  std::vector<PageId> leaves;
  std::vector<Entry> result;
  std::optional<std::size_t> leafDepth;
  (void)audit(root_, 0, leafDepth, visited, leaves, result);
  for (std::size_t i = 0; i < leaves.size(); ++i) {
    const auto expected = i + 1 < leaves.size() ? leaves[i + 1] : PageId{};
    if (load(leaves[i]).next != expected) malformed();
  }
  return result;
}

void BPlusTree::collect(std::vector<Page>& writes, std::vector<PageId>& frees) const {
  for (const auto& [id, node] : nodes_) if (changed_.contains(id)) writes.push_back(encode(id, node));
  frees.insert(frees.end(), released_.begin(), released_.end());
}

} // namespace zenthrildb::detail
