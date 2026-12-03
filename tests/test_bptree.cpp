#include "core/BPlusTree.hpp"
#include "core/DatabaseRuntime.hpp"
#include "storage/BinaryIO.hpp"
#include "storage/DatabaseWalPath.hpp"
#include "storage/IoFaultInjector.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string_view>

using namespace zenthrildb;
using detail::BPlusTree;
namespace {
std::string key(unsigned n) {
  std::ostringstream s;
  s << 'k' << std::setfill('0') << std::setw(5) << n;
  return s.str();
}

template<class Fn> void rejects(Fn&& f) {
  bool rejected = false;
  try { f(); } catch (const std::exception&) { rejected = true; }
  if (!rejected) throw std::runtime_error("Expected B+Tree operation to be rejected");
}

struct MemoryTree {
  PageId root = 4;
  PageId next = 5;
  std::map<PageId, Page> pages{{4, BPlusTree::emptyLeaf(4)}};
  BPlusTree open() {
    return BPlusTree(root, [this](PageId id) { return pages.at(id); }, [this] { return next++; });
  }
  void finish(const BPlusTree& tree) {
    std::vector<Page> writes;
    std::vector<PageId> frees;
    tree.collect(writes, frees);
    for (auto& p : writes) pages.insert_or_assign(p.header().pageId, std::move(p));
    for (auto id : frees) assert(pages.erase(id) == 1);
    root = tree.root();
  }
  void matches(const std::map<std::string, PageId>& model) {
    auto t = open();
    std::unordered_set<PageId> seen;
    const auto ordered = t.validate(seen);
    assert(seen.size() == pages.size());
    assert(ordered.size() == model.size());
    auto cursor = model.begin();
    for (const auto& [k, v] : ordered) { assert(k == cursor->first && v == cursor->second); ++cursor; }
  }
};

void memoryCases() {
  for (int order = 0; order != 3; ++order) {
    MemoryTree m;
    std::map<std::string, PageId> model;
    m.matches(model);
    auto t = m.open();
    assert(!t.find("absent"));
    rejects([&] { t.insert("", 999); });
    rejects([&] { t.insert(std::string(256, 'x'), 999); });
    std::vector<unsigned> input(410);
    std::iota(input.begin(), input.end(), 0u);
    std::mt19937 rng(1109);
    if (order == 1) std::reverse(input.begin(), input.end());
    if (order == 2) std::shuffle(input.begin(), input.end(), rng);
    for (auto n : input) {
      auto x = m.open();
      x.insert(key(n), n + 1000);
      m.finish(x);
      model.emplace(key(n), n + 1000);
    }
    m.matches(model);
    const auto internal = std::count_if(m.pages.begin(), m.pages.end(), [](const auto& p) {
      std::size_t offset = 6;
      return binary::readLittleEndian<std::uint16_t>(p.second.payload(), offset) == 1;
    });
    assert(internal > 1); // More than one internal node: leaf and internal split occurred.
    auto read = m.open();
    for (auto n : input) assert(read.find(key(n)) == n + 1000);
    assert(!read.find(key(999)));
    const auto bounded = read.range("k00010", "k00020", 5);
    assert(bounded.size() == 5 && bounded.front().first == key(10) && bounded.back().first == key(14));
    assert(read.range("k00020", "k00010", 5).empty());
    assert(read.range("k00409", std::nullopt, 100).size() == 1);
    rejects([&] { read.insert(key(100), 555); });

    // A bad child reference and a cycle must be rejected during structural validation.
    for (const auto target : {m.root, PageId{999999}}) {
      auto damaged = m;
      std::size_t firstRef = 10;
      binary::writeLittleEndian<PageId>(damaged.pages.at(damaged.root).payload(), firstRef, target);
      rejects([&] { damaged.matches(model); });
    }
    // A zero length and an inverted order are independent decoding failures.
    MemoryTree bad;
    auto leaf = bad.open();
    leaf.insert("a", 888); leaf.insert("b", 889);
    bad.finish(leaf);
    auto invalidSize = bad;
    std::size_t lenOffset = 14;
    binary::writeLittleEndian<std::uint16_t>(invalidSize.pages.at(invalidSize.root).payload(), lenOffset, 0);
    rejects([&] { std::unordered_set<PageId> seen; (void)invalidSize.open().validate(seen); });
    bad.pages.at(bad.root).payload()[16] = static_cast<Byte>('z');
    rejects([&] { std::unordered_set<PageId> seen; (void)bad.open().validate(seen); });

    std::shuffle(input.begin(), input.end(), rng);
    for (auto n : input) {
      auto x = m.open();
      assert(x.erase(key(n)));
      assert(!x.erase(key(n)));
      m.finish(x);
      model.erase(key(n));
      if (model.size() % 13 == 0) m.matches(model);
    }
    assert(m.pages.size() == 1); // Merge reduced a multi-level tree to one empty leaf.
    m.matches(model);
  }
  MemoryTree binaryKeys;
  auto t = binaryKeys.open();
  const std::string nul("\0", 1), high(255, static_cast<char>(0xff));
  t.insert(high, 333);
  t.insert(nul, 334);
  binaryKeys.finish(t);
  const auto entries = binaryKeys.open().range(std::nullopt, std::nullopt, 3);
  assert(entries.size() == 2 && entries[0].first == nul && entries[1].first == high);
}

struct Sandbox {
  std::filesystem::path dir = std::filesystem::temp_directory_path() /
    ("zenthrildb-bptree-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  Sandbox() {
    if (!std::filesystem::create_directory(dir)) throw std::runtime_error("Cannot create B+Tree test directory");
  }
  ~Sandbox() { std::error_code e; std::filesystem::remove_all(dir,e); }
};

std::string bytes(const std::filesystem::path& file) {
  std::ifstream in(file, std::ios::binary);
  if (!in) throw std::runtime_error("Cannot read B+Tree test fixture");
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void verifyUnchanged(const std::filesystem::path& p, bool accepted) {
  const auto wb = bytes(databaseWalPath(p));
  const auto db = bytes(p);
  if (accepted) assert(DatabaseRuntime::verifyDatabase(p).pagesChecked >= 6);
  else rejects([&] { (void)DatabaseRuntime::verifyDatabase(p); });
  assert(db == bytes(p) && wb == bytes(databaseWalPath(p)));
}

void clonePair(const std::filesystem::path& a, const std::filesystem::path& b) {
  std::filesystem::copy_file(a,b);
  std::filesystem::copy_file(databaseWalPath(a),databaseWalPath(b));
}

void legacyIndexOwnership() {
  Sandbox sb;
  const auto path = sb.dir / "legacy.zdb";
  PageId assigned{}, reserved{};
  {
    // Recreate a Stage 8 low-level manager graph that permitted generic Index pages.
    FileManager files;
    files.createDatabase(path, true);
    LogManager wal(databaseWalPath(path), files.header(), files.walIdentity(), false, files.ownership());
    TransactionManager transactions(wal);
    StorageMutationCoordinator mutations(files, wal, transactions);
    FreePageManager freePages(files, mutations);
    freePages.load();
    MetadataManager metadata(files, freePages, mutations);
    metadata.saveMetadata();
    (void)metadata.createTable("legacy");
    PageManager pages(files, freePages, metadata);
    auto a = pages.allocatePage(PageType::Index, "legacy");
    auto b = pages.allocatePage(PageType::Index, "future");
    assigned = a.header().pageId;
    reserved = b.header().pageId;
    a.header().usedBytes = b.header().usedBytes = 1;
    a.payload()[0] = 42;
    b.payload()[0] = 43;
    pages.writePage(a);
    pages.writePage(b);
  }
  verifyUnchanged(path, true);
  {
    DatabaseRuntime db(path);
    rejects([&] { (void)db.records().enableIndex("legacy"); });
    assert(db.renameTable("legacy", "renamed"));
    rejects([&] { (void)db.records().enableIndex("renamed"); });
    (void)db.createTable("future");
    assert(db.dropTable("future"));
    (void)db.createTable("indexed");
    assert(db.records().enableIndex("indexed"));
    rejects([&] { (void)db.renameTable("indexed", "future"); });
    assert(db.tableExists("indexed") && !db.tableExists("future"));
    assert(db.records().rangeIndexed("indexed", std::nullopt, std::nullopt, 1).empty());
    assert(db.dropTable("renamed"));
  }
  verifyUnchanged(path, true);
  {
    FileManager files;
    files.openDatabase(path);
    const auto a = files.readPage(assigned);
    const auto b = files.readPage(reserved);
    assert(a.header().pageType == PageType::Index && a.payload()[0] == 42);
    assert(b.header().pageType == PageType::Index && b.payload()[0] == 43);
  }
}

void diskCases() {
  Sandbox sb;
  const auto db = sb.dir / "index.zdb";
  const std::vector<Byte> value{1,2,3}, newer{7,8};
  {
    DatabaseRuntime runtime(db, true);
    (void)runtime.createTable("legacy");
    runtime.records().put("legacy", "first", value);
    rejects([&] { (void)runtime.records().enableIndex("legacy"); });
    assert(runtime.records().get("legacy", "first") == value);
    (void)runtime.createTable("index");
    assert(runtime.records().enableIndex("index"));
    assert(!runtime.records().enableIndex("index"));
    assert(runtime.records().rangeIndexed("index", std::nullopt, std::nullopt, 100).empty());
    rejects([&] { runtime.records().put("index", std::string(256, 'a'), value); });
    for (unsigned i = 0; i < 40; ++i) runtime.records().put("index", key(i), value);
    runtime.records().put("index", key(3), newer);
    assert(runtime.records().get("index", key(3)) == newer);
    const auto list = runtime.records().rangeIndexed("index", "k00002", "k00006", 3);
    assert(list.size()==3 && list[1].first==key(3) && list[1].second==newer);
    assert(runtime.renameTable("index","renamed"));
    (void)runtime.checkConsistency();
  }
  verifyUnchanged(db,true);
  const auto snapshot = sb.dir / "snapshot";
  DatabaseRuntime::snapshotTo(db, snapshot, true);
  verifyUnchanged(snapshot / db.filename(), true);
  {
    DatabaseRuntime runtime(db);
    assert(runtime.records().get("renamed",key(3)) == newer);
    for (unsigned i = 0; i < 40; ++i) assert(runtime.records().erase("renamed",key(i)));
    assert(runtime.records().rangeIndexed("renamed",std::nullopt,std::nullopt,100).empty());
    runtime.records().put("renamed",key(100),value); // Reuse heap/Index free pages.
    assert(runtime.dropTable("renamed"));
    (void)runtime.checkConsistency();
  }
  verifyUnchanged(db,true);
  {
    DatabaseRuntime runtime(db);
    assert(!runtime.tableExists("renamed") && runtime.records().get("legacy","first") == value);
  }
}
} // namespace

#ifdef ZENTHRILDB_ENABLE_FAULT_INJECTION
int launchIndexedFaultChild(const char*, const std::filesystem::path&, const char*, IoFaultPoint);
namespace {
void mutationFaults(const char* executable) {
  Sandbox sb;
  const auto split = sb.dir / "split.zdb";
  const auto merge = sb.dir / "merge.zdb";
  const std::vector<Byte> value{1,2,3};
  {
    DatabaseRuntime db(split,true);
    (void)db.createTable("tree");
    assert(db.records().enableIndex("tree"));
    for (unsigned i=0;i<15;++i) db.records().put("tree",key(i),value);
  }
  clonePair(split,merge);
  {
    DatabaseRuntime db(merge);
    db.records().put("tree",key(15),value);
    assert(db.records().erase("tree",key(0)));
    assert(db.records().erase("tree",key(1)));
  }
  for (const bool erase : {false,true}) {
    const auto source = erase ? merge : split;
    const auto subject = erase ? key(2) : key(15);
    const auto prefix = erase ? "merge-" : "split-";
    const auto childAction = erase ? "index-erase" : "index-put";
    const auto assertState = [&](const std::filesystem::path& path, bool committed) {
      {
        DatabaseRuntime db(path);
        assert(db.records().get("tree",subject).has_value() == (erase ? !committed : committed));
        const auto all = db.records().rangeIndexed("tree",std::nullopt,std::nullopt,100);
        assert(all.size() == (erase ? (committed?13u:14u) : (committed?16u:15u)));
        (void)db.checkConsistency();
      }
      verifyUnchanged(path,true);
      const auto data=bytes(path), wal=bytes(databaseWalPath(path));
      { DatabaseRuntime db(path); (void)db.checkConsistency(); }
      assert(data==bytes(path) && wal==bytes(databaseWalPath(path)));
    };
    for (const bool committed : {false,true}) {
      const auto path = sb.dir / (std::string(prefix)+(committed?"after.zdb":"before.zdb"));
      clonePair(source,path);
      const auto phase = committed ? IoFaultPoint::MutationCommitted : IoFaultPoint::MutationBeforeCommit;
      assert(launchIndexedFaultChild(executable,path,childAction,phase)==91);
      if (!committed) verifyUnchanged(path,false);
      assertState(path,committed);
    }
    const auto path = sb.dir / (std::string(prefix)+"io.zdb");
    clonePair(source,path);
    {
      DatabaseRuntime db(path);
      IoFaultInjector::arm(IoFaultPoint::PageWrite,2);
      rejects([&]{
        if (erase) (void)db.records().erase("tree",subject);
        else db.records().put("tree",subject,value);
      });
      IoFaultInjector::clear();
      rejects([&]{(void)db.records().get("tree",subject);});
    }
    assertState(path,false);
  }
}
} // namespace
#endif

void test_bptree(const char* executable) {
  memoryCases();
  legacyIndexOwnership();
  diskCases();
#ifdef ZENTHRILDB_ENABLE_FAULT_INJECTION
  mutationFaults(executable);
#else
  (void)executable;
#endif
}
