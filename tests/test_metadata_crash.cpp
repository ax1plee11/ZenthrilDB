#include "core/DatabaseRuntime.hpp"
#include "storage/IoFaultInjector.hpp"
#include "storage/DatabaseWalPath.hpp"
#include "tests/IndependentStorageInspector.hpp"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#ifdef _WIN32
#include <Windows.h>
#else
#include <cerrno>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif
using namespace zenthrildb;
namespace {
std::string bytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("Cannot read metadata fixture");
  return {std::istreambuf_iterator<char>(in), {}};
}
std::size_t frameCount(const std::filesystem::path& database) {
  const auto wal = stage8::independent::read(databaseWalPath(database));
  std::size_t offset = 60, count = 0;
  while (offset < wal.size()) {
    offset += 36 + static_cast<std::size_t>(stage8::independent::number(wal, offset + 28));
    ++count;
  }
  assert(offset == wal.size());
  return count;
}
void perform(DatabaseRuntime& db, const std::string& action) {
  const std::vector<Byte> value{Byte{0}, Byte{255}, Byte{17}};
  if (action == "allocate") (void)db.createTable("newtable");
  else if (action == "index-put") db.records().put("tree", "k00015", value);
  else if (action == "index-erase") { if (!db.records().erase("tree", "k00002")) throw std::runtime_error("Missing indexed record"); }
  else if (action == "merge") { if (!db.records().erase("keep", "k0")) throw std::runtime_error("Missing k0"); }
  else if (action == "update") db.records().put("keep", "confirmed", value);
  else if (action == "reuse" || action == "directory") db.records().put("keep", "new", value);
  else if (action == "free") { if (!db.records().erase("victim", "b")) throw std::runtime_error("Missing victim"); }
  else if (action == "drop") { if (!db.dropTable("victim")) throw std::runtime_error("Missing victim table"); }
  else if (action == "rename") { if (!db.renameTable("victim", "renamed")) throw std::runtime_error("Missing renamed table"); }
  else throw std::invalid_argument("Unknown metadata mutation");
}
int child(const char* executable, const std::filesystem::path& db, const std::string& action,
          const std::string& phase) {
#ifdef _WIN32
  (void)executable;
  std::wstring program(32768, L'\0');
  const auto size = GetModuleFileNameW(nullptr, program.data(), static_cast<DWORD>(program.size()));
  if (!size || size >= program.size()) throw std::runtime_error("Cannot find metadata child");
  program.resize(size);
  auto command = L"\"" + program + L"\" --metadata-child \"" + db.wstring() + L"\" " +
    std::wstring(action.begin(), action.end()) + L" " + std::wstring(phase.begin(), phase.end());
  STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION process{};
  if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                      nullptr, nullptr, &startup, &process)) throw std::runtime_error("Cannot start metadata child");
  CloseHandle(process.hThread);
  if (WaitForSingleObject(process.hProcess, 45000) != WAIT_OBJECT_0) {
    TerminateProcess(process.hProcess, 3); WaitForSingleObject(process.hProcess, 5000);
    CloseHandle(process.hProcess); throw std::runtime_error("Metadata child timeout");
  }
  DWORD status{}; const auto ok = GetExitCodeProcess(process.hProcess, &status); CloseHandle(process.hProcess);
  if (!ok) throw std::runtime_error("Cannot read metadata child status");
  return static_cast<int>(status);
#else
  const auto pid = fork();
  if (pid < 0) throw std::runtime_error("Cannot fork metadata child");
  if (pid == 0) {
    execl(executable, executable, "--metadata-child", db.c_str(), action.c_str(), phase.c_str(), nullptr);
    _exit(127);
  }
  int status{}; const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
  for (;;) {
    const auto result = waitpid(pid, &status, WNOHANG);
    if (result == pid) break;
    if (result < 0 && errno != EINTR) throw std::runtime_error("Cannot wait for metadata child");
    if (std::chrono::steady_clock::now() > deadline) {
      kill(pid, SIGKILL); while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
      throw std::runtime_error("Metadata child timeout");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (!WIFEXITED(status)) throw std::runtime_error("Unexpected metadata child termination");
  return WEXITSTATUS(status);
#endif
}
void copyPair(const std::filesystem::path& from, const std::filesystem::path& to) {
  std::filesystem::create_directory(to.parent_path());
  std::filesystem::copy_file(from, to);
  std::filesystem::copy_file(databaseWalPath(from), databaseWalPath(to));
}
void verifyRepeated(const char* executable, const std::filesystem::path& path, const stage8::Snapshot& expected) {
  assert(child(executable, path, "verify", "0") == 0);
  assert(stage8::inspect(path) == expected);
  const auto data = bytes(path), wal = bytes(databaseWalPath(path));
  assert(child(executable, path, "verify", "0") == 0);
  assert(stage8::inspect(path) == expected);
  assert(bytes(path) == data && bytes(databaseWalPath(path)) == wal);
}
struct Phase { IoFaultPoint point; std::size_t occurrence; const char* name; };
std::string encode(const Phase& phase) {
  return std::to_string(static_cast<unsigned>(phase.point)) + ":" + std::to_string(phase.occurrence);
}
}

int launchIndexedFaultChild(const char* executable, const std::filesystem::path& path,
                            const char* action, IoFaultPoint phase) {
  return child(executable, path, action, encode({phase, 1, "indexed mutation"}));
}

int runMetadataAtomicityChild(const char* path, const char* actionArg, const char* phaseArg) {
  try {
    const std::string action(actionArg), phase(phaseArg);
    if (action == "repair") {
      IoFaultInjector::armCrash(IoFaultPoint::RecoveryPageRepair);
      DatabaseRuntime db(path); return 4;
    }
    DatabaseRuntime db(path);
    if (action == "verify") {
      // Exercise the index built during open, before checkConsistency rebuilds it.
      for (const auto& table : db.listTables()) {
        const auto rows = db.records().scan(table);
        for (const auto& [key, value] : rows)
          assert(db.records().get(table, key) == value);
        for (const auto* key : {"new", "b", "confirmed", "recycle"}) {
          const auto present = std::any_of(rows.begin(), rows.end(),
              [key](const auto& row) { return row.first == key; });
          assert(db.records().get(table, key).has_value() == present);
        }
      }
      (void)db.checkConsistency();
      return 0;
    }
    const auto delimiter = phase.find(':');
    if (delimiter == std::string::npos) return 5;
    IoFaultInjector::armCrash(static_cast<IoFaultPoint>(std::stoul(phase.substr(0, delimiter))),
                             std::stoull(phase.substr(delimiter + 1)));
    perform(db, action);
    return 6; // Every requested crash boundary must actually be reached.
  } catch (const std::exception& error) {
    std::cerr << "Metadata child: " << error.what() << '\n'; return 7;
  }
}

void test_metadata_crash(const char* executable) {
  const auto root = std::filesystem::temp_directory_path() /
    ("zdb-stage8-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directory(root);
  const auto source = root / "seed.zdb";
  {
    DatabaseRuntime db(source, true);
    (void)db.createTable("keep"); (void)db.createTable("victim"); (void)db.createTable("pool");
    const std::vector<Byte> value{Byte{1}, Byte{0}, Byte{255}};
    db.records().put("keep", "confirmed", value);
    for (auto key : {"a", "b", "c"}) db.records().put("victim", key, value);
    db.records().put("pool", "recycle", value);
    assert(db.records().erase("pool", "recycle"));
    (void)db.checkConsistency();
  }
  const auto before = stage8::inspect(source);
  std::size_t crashes = 0, failures = 0;
  const std::vector<Phase> common{
    {IoFaultPoint::MutationPrepared,1,"RAM"},
    {IoFaultPoint::MutationBeginDurable,1,"BEGIN durable"},
    {IoFaultPoint::MutationImageDurable,1,"page image durable"},
    {IoFaultPoint::MutationPageWritten,1,"data page"},
    {IoFaultPoint::MutationPagesDurable,1,"all pages durable"},
    {IoFaultPoint::MutationBeforeCommit,1,"before COMMIT"},
    {IoFaultPoint::MutationCommitted,1,"COMMIT durable"},
    {IoFaultPoint::WalPartialWrite,1,"partial BEGIN frame"},
    {IoFaultPoint::WalPartialWrite,2,"partial page-image frame"},
  };
  for (const std::string action : {"allocate", "reuse", "update", "free", "drop", "rename"}) {
    const auto reference = root / ("reference-" + action) / "test.zdb";
    copyPair(source, reference);
    { DatabaseRuntime db(reference); perform(db, action); (void)db.checkConsistency(); }
    const auto after = stage8::inspect(reference);
    const auto commitOccurrence = frameCount(reference) - frameCount(source);
    std::vector<Phase> phases = common;
    // Each seed mutation fits in the existing file. Only BEGIN, changed
    // page images and COMMIT belong in its WAL suffix.
    const std::size_t changed = action == "update" ? 1 : action == "rename" ? 2 :
                                action == "drop" ? 7 : action == "free" ? 5 : 4;
    assert(commitOccurrence == changed + 2);
    for (std::size_t i = 2; i <= changed; ++i)
      phases.push_back({IoFaultPoint::MutationPageWritten, i, "changed page"});
#ifdef ZENTHRILDB_ENABLE_FAULT_INJECTION
    for (const auto& phase : phases) {
      const auto path = root / ("crash-" + std::to_string(crashes)) / "test.zdb";
      copyPair(source, path);
      std::cerr << "metadata crash " << action << " / " << phase.name << '\n';
      assert(child(executable, path, action, encode(phase)) == 91);
      verifyRepeated(executable, path, phase.point == IoFaultPoint::MutationCommitted ? after : before);
      ++crashes;
    }
    std::vector<Phase> faults{
      {IoFaultPoint::WalWrite,1,"WAL write"}, {IoFaultPoint::WalPartialWrite,2,"torn WAL image"},
      {IoFaultPoint::WalSync,1,"WAL sync"}, {IoFaultPoint::PageWrite,1,"data write"},
      {IoFaultPoint::PageSync,1,"data sync"}, {IoFaultPoint::NoSpace,1,"ENOSPC"},
      {IoFaultPoint::MutationPrepared,1,"RAM failure"},
      {IoFaultPoint::MutationPageWritten,changed,"last changed page failure"},
      {IoFaultPoint::MutationBeforeCommit,1,"precommit failure"},
      {IoFaultPoint::MutationCommitted,1,"postcommit failure"},
      {IoFaultPoint::WalWrite,commitOccurrence,"COMMIT write failure"},
      {IoFaultPoint::WalPartialWrite,commitOccurrence,"partial COMMIT frame"},
      {IoFaultPoint::WalSync,commitOccurrence,"COMMIT sync failure (outcome unknown)"},
    };
    for (const auto& fault : faults) {
      const auto path = root / ("io-" + std::to_string(failures)) / "test.zdb";
      copyPair(source, path);
      {
        DatabaseRuntime db(path);
        IoFaultInjector::arm(fault.point, fault.occurrence);
        bool failed = false;
        try { perform(db, action); } catch (const std::exception&) { failed = true; }
        IoFaultInjector::clear();
        assert(failed);
        bool unusable = false;
        try { (void)db.records().get("keep", "confirmed"); } catch (const std::exception&) { unusable = true; }
        assert(unusable); // mutated RAM must not remain accessible following uncertain I/O
        bool catalogUnusable = false;
        try { (void)db.listTables(); } catch (const std::exception&) { catalogUnusable = true; }
        assert(catalogUnusable);
      }
      // Failed COMMIT sync is not an acknowledged commit. In this deterministic
      // process/OS-cache model its complete flushed frame survives; power loss
      // may yield either result and is explicitly outside this injection test.
      const auto committed = fault.point == IoFaultPoint::MutationCommitted ||
        (fault.point == IoFaultPoint::WalSync && fault.occurrence == commitOccurrence);
      verifyRepeated(executable, path, committed ? after : before);
      ++failures;
    }
#else
    (void)phases;
    (void)commitOccurrence;
    verifyRepeated(executable, reference, after);
#endif
  }
  // The 193rd key splits the inline index. Removing its smallest key
  // merges the two leaves and frees both pages in the unlink transaction.
  auto seed = root / "index.zdb";
  {
    DatabaseRuntime db(seed, true);
    (void)db.createTable("keep");
    assert(db.records().enableCompactIndex("keep"));
    for (int i = 0; i < 192; ++i) db.records().put("keep", "k" + std::to_string(i), {});
  }
  for (const std::string action : {"reuse", "merge"}) {
    const auto oldState = stage8::inspect(seed);
    const auto ref = root / ("index-" + action) / "test.zdb";
    copyPair(seed, ref);
    { DatabaseRuntime db(ref); perform(db, action); }
    const auto newState = stage8::inspect(ref);
    if (action == "reuse") assert(newState.totalPages == oldState.totalPages + 3);
    else assert(newState.freeIds.size() == oldState.freeIds.size() + 3);
    verifyRepeated(executable, ref, newState);
#ifdef ZENTHRILDB_ENABLE_FAULT_INJECTION
    if (action == "reuse") {
      IoFaultInjector::arm(IoFaultPoint::IndexLeafLoad);
      DatabaseRuntime lazy(ref);
      assert(IoFaultInjector::isArmed(IoFaultPoint::IndexLeafLoad));
      bool failed = false;
      try { (void)lazy.records().get("keep", "k0"); }
      catch (const std::exception&) { failed = true; }
      assert(failed);
      IoFaultInjector::clear();
      assert(lazy.records().get("keep", "k0").has_value());
      IoFaultInjector::arm(IoFaultPoint::IndexLeafLoad);
      assert(lazy.records().get("keep", "k0").has_value());
      assert(IoFaultInjector::isArmed(IoFaultPoint::IndexLeafLoad));
      failed = false;
      try { (void)lazy.records().get("keep", "new"); }
      catch (const std::exception&) { failed = true; }
      assert(failed);
      IoFaultInjector::clear();
      assert(lazy.records().get("keep", "new").has_value());
    }
    for (const auto phase : {Phase{IoFaultPoint::MutationPageWritten, 2, "index write"},
                             Phase{IoFaultPoint::MutationBeforeCommit, 1, "index before commit"},
                             Phase{IoFaultPoint::MutationCommitted, 1, "index committed"}}) {
      const auto path = root / ("index-crash-" + std::to_string(crashes)) / "test.zdb";
      copyPair(seed, path);
      assert(child(executable, path, action, encode(phase)) == 91);
      verifyRepeated(executable, path, phase.point == IoFaultPoint::MutationCommitted ? newState : oldState);
      ++crashes;
    }
#endif
    seed = ref;
  }
  // Growing the directory (92 entries -> chained format) also allocates a
  // metadata continuation; test header expansion and replay of that batch.
  const auto large = root / "large.zdb";
  {
    DatabaseRuntime db(large, true); (void)db.createTable("keep");
    for (int i = 0; i < 91; ++i) db.records().put("keep", "k" + std::to_string(i), {});
  }
  const auto largeBefore = stage8::inspect(large);
  const auto largeRef = root / "large-ref" / "test.zdb"; copyPair(large, largeRef);
  { DatabaseRuntime db(largeRef); perform(db, "directory"); }
  const auto largeAfter = stage8::inspect(largeRef);
#ifdef ZENTHRILDB_ENABLE_FAULT_INJECTION
  for (const auto& phase : std::vector<Phase>{
    {IoFaultPoint::MutationHeaderWritten,1,"expanded header"},
    {IoFaultPoint::MutationPageWritten,3,"directory root"},
    {IoFaultPoint::MutationPageWritten,4,"directory continuation"},
    {IoFaultPoint::MutationBeforeCommit,1,"growth before COMMIT"},
    {IoFaultPoint::MutationCommitted,1,"growth COMMIT"}}) {
    const auto path = root / ("growth-" + std::to_string(crashes)) / "test.zdb"; copyPair(large, path);
    assert(child(executable, path, "directory", encode(phase)) == 91);
    verifyRepeated(executable, path, phase.point == IoFaultPoint::MutationCommitted ? largeAfter : largeBefore);
    ++crashes;
  }
  for (const auto point : {IoFaultPoint::HeaderWrite, IoFaultPoint::WalWrite, IoFaultPoint::WalSync}) {
    const auto path = root / ("growth-io-" + std::to_string(failures)) / "test.zdb"; copyPair(large, path);
    {
      DatabaseRuntime db(path); IoFaultInjector::arm(point, point == IoFaultPoint::HeaderWrite ? 1 : 2);
      bool failed = false;
      try { perform(db, "directory"); } catch (const std::exception&) { failed = true; }
      IoFaultInjector::clear(); assert(failed);
    }
    verifyRepeated(executable, path, largeBefore); ++failures;
  }
  // Recovery itself is interrupted twice. Each new process repairs at least
  // one actual corrupted page before exiting; two later opens are identical.
  const auto repair = root / "repair" / "test.zdb"; copyPair(source, repair);
  {
    std::fstream file(repair, std::ios::binary | std::ios::in | std::ios::out);
    for (const int id : {2,3}) { file.seekp(48 + id * 8192 + 40); file.put('\x7f'); }
    file.close(); assert(file);
  }
  assert(child(executable, repair, "repair", "0") == 91);
  assert(child(executable, repair, "repair", "0") == 91);
  verifyRepeated(executable, repair, before);
  crashes += 2;
#else
  verifyRepeated(executable, largeRef, largeAfter);
  (void)largeBefore;
#endif
  std::cout << "Stage8 metadata matrix: " << crashes << " crash boundaries, " << failures
            << " injected failures; repeated independent verification passed\n";
  const auto concurrent = root / "concurrent.zdb";
  {
    DatabaseRuntime db(concurrent, true); (void)db.createTable("stable");
    std::exception_ptr error; std::mutex errorMutex;
    std::vector<std::thread> workers;
    for (int id = 0; id != 4; ++id) workers.emplace_back([&, id] {
      try {
        const auto table = "worker" + std::to_string(id);
        for (int round = 0; round != 2; ++round) {
          (void)db.createTable(table);
          const std::vector<Byte> value{static_cast<Byte>(id), static_cast<Byte>(round)};
          db.records().put(table, "temporary", value);
          assert(db.records().erase(table, "temporary"));
          db.records().put(table, "reused", value);
          assert(db.dropTable(table));
        }
        const std::vector<Byte> confirmed{static_cast<Byte>(id)};
        db.records().put("stable", "key" + std::to_string(id), confirmed);
      } catch (...) { std::lock_guard lock(errorMutex); if (!error) error = std::current_exception(); }
    });
    for (auto& worker : workers) worker.join();
    if (error) std::rethrow_exception(error);
    (void)db.checkConsistency();
  }
  const auto concurrentState = stage8::inspect(concurrent);
  assert(concurrentState.tables.size() == 1 && concurrentState.tables.at("stable").size() == 4);
  verifyRepeated(executable, concurrent, concurrentState);
  // Only files under this uniquely-created temporary fixture tree are removed.
  std::filesystem::remove_all(root);
}
