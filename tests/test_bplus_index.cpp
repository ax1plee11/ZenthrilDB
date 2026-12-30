#include "core/BPlusTreeIndex.hpp"

#include <map>
#include <random>

using namespace zenthrildb;

static void check(bool valid) {
  if (!valid) throw std::runtime_error("B+ index disagrees with reference map");
}

static void reject(std::vector<BPlusTreeIndex::Entry> entries, std::size_t fanout = 4) {
  try {
    BPlusTreeIndex index(std::move(entries), fanout);
  } catch (const std::invalid_argument&) {
    return;
  }
  throw std::runtime_error("Invalid index accepted");
}

int main() {
  reject({}, 2);
  reject({{"", 4}});
  reject({{"system", kPageDirectoryPageId}});
  reject({{"dup", 4}, {"other", 5}, {"dup", 6}});
  std::mt19937 random(901);
  for (const auto fanout : {3u, 4u, 17u, 64u}) {
    for (const auto size : {0u, 1u, fanout, fanout + 1, 4097u}) {
      std::map<std::string, PageId> expected;
      std::vector<BPlusTreeIndex::Entry> entries;
      for (unsigned i = 0; i < size; ++i) {
        std::string key = std::to_string(i * 2);
        if (i % 7 == 0) key.append("\0\xff", 2);
        const auto page = kFirstUserPageId + i;
        expected.emplace(key, page);
        entries.push_back({key, page});
      }
      std::shuffle(entries.begin(), entries.end(), random);
      BPlusTreeIndex index(std::move(entries), fanout);
      for (const auto& [key, page] : expected) {
        check(index.find(key) == page);
        check(!index.find(key + "!"));
      }
      check(!index.find("") && !index.find("z"));
      auto compare = [&](std::string_view low, std::string_view high) {
        auto it = expected.lower_bound(std::string(low));
        for (const auto& entry : index.range(low, high)) {
          check(entry.key >= low && entry.key < high);
          check(it != expected.end() && it->first == entry.key && it->second == entry.page);
          ++it;
        }
        check(it == expected.end() || it->first >= high);
      };
      compare("", "z");
      compare("2", "2");
      compare("z", "");
      for (int i = 0; i < 200; ++i)
        compare(std::to_string(random() % 9000), std::to_string(random() % 9000));
      for (unsigned i = 0; i < 500; ++i) {
        const auto key = std::to_string(random() % 256);
        if (expected.contains(key)) {
          check(index.erase(key));
          check(!index.erase(key));
          expected.erase(key);
        } else {
          const auto id = kFirstUserPageId + size + i;
          index.insert({key, id});
          expected.emplace(key, id);
          check(index.find(key) == id);
        }
        if (i % 50 == 0) compare("", "z");
      }
      while (!expected.empty()) {
        auto it = random() % 2 ? expected.begin() : std::prev(expected.end());
        check(index.erase(it->first));
        expected.erase(it);
      }
      compare("", "z");
    }
  }
}
