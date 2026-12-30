#include "core/DatabaseRuntime.hpp"
#include "storage/IoFaultInjector.hpp"
#include "tests/TestDatabaseFiles.hpp"
#include <iostream>
#include <array>
#include <future>
#include <barrier>

using namespace zenthrildb;

int main(int argc, char** argv) try {
  if (argc != 3 && argc != 4) return 1;
  const std::string mode(argv[1]);
  const bool mixed = std::string_view(argv[2]).starts_with("mixed-");
  const auto path = std::filesystem::absolute(argv[2]);
  const std::vector<Byte> oldValue{1}, newValue{2};
  if (argc == 4) {
    const bool committed = mode == "new";
    {
      DatabaseRuntime db(path);
      auto& r = db.records();
      if (mixed && r.rangeIndexed("t", std::nullopt, std::nullopt, 256).size() !=
                       (committed ? 192u : 193u)) return 24;
      if (r.get("u", "balance") != (committed ? newValue : oldValue) ||
          r.get("u", "added").has_value() != committed ||
          r.get("t", "a") != (committed ? newValue : oldValue) ||
          r.get("t", "b").has_value() == committed ||
          r.get("t", "c").has_value() == committed ||
          r.get("t", "new").has_value() != committed ||
          r.scan("t").size() != (committed ? 192u : 193u)) return 2;
      (void)db.checkConsistency();
    }
    if (std::string_view(argv[3]) == "cleanup") removeTestDatabaseArtifacts(path);
    return 0;
  }
  DatabaseRuntime db(path, true);
  (void)db.createTable("t");
  auto& r = db.records();
  (void)db.createTable("u");
  if (mixed && (!r.enableIndex("t") || !r.enableCompactIndex("u"))) return 25;
  r.put("u", "balance", oldValue);
  const std::array<std::string_view, 2> names{"t", "u"};
  auto seed = r.begin("t");
  for (int i = 0; i < 190; ++i) seed.put(std::to_string(i), oldValue);
  for (auto k : {"a", "b", "c"}) seed.put(k, oldValue);
  seed.commit();
  if (mixed) {
    const std::array<std::string_view, 3> keys{"a", "missing", "a"};
    const auto values = r.getMany("t", keys);
    if (values.size() != 3 || values[0] != oldValue || values[1] || values[2] != oldValue) return 26;
  }
  auto cancelled = r.begin("t");
  cancelled.erase("a");
  cancelled.rollback();
  try { cancelled.commit(); return 3; } catch (const std::logic_error&) {}
  auto stale = r.begin("t");
  stale.erase("a");
  r.put("t", "b", newValue);
  try { stale.commit(); return 4; } catch (const std::runtime_error&) {}
  auto reader = r.beginSnapshot(names);
  auto conflict = r.beginSnapshot(names);
  conflict.erase("u", "balance");
  auto cancelledGroup = r.beginSnapshot(names);
  cancelledGroup.erase("t", "a");
  cancelledGroup.put("u", "balance", newValue);
  cancelledGroup.rollback();
  if (r.get("u", "balance") != oldValue) return 8;
  auto tx = r.beginSnapshot(names);
  tx.put("u", "balance", newValue);
  tx.put("u", "added", {});
  tx.put("t", "a", newValue);
  tx.erase("t", "b");
  tx.erase("t", "c");
  tx.put("t", "new", oldValue);
  tx.put("t", "new", {});
  if (r.get("t", "a") != oldValue || r.get("t", "new")) return 5;
  if (mode == "partial") IoFaultInjector::armCrash(IoFaultPoint::MutationPageWritten, 2);
  if (mode == "before") IoFaultInjector::armCrash(IoFaultPoint::MutationBeforeCommit);
  if (mode == "after") IoFaultInjector::armCrash(IoFaultPoint::MutationCommitted);
  if (tx.get("t", "b") || tx.get("u", "balance") != newValue ||
      tx.get("t", "new") != std::vector<Byte>{}) return 9;
  std::async(std::launch::async, [&] { tx.commit(); }).get();
  if (reader.get("t", "a") != oldValue || reader.get("u", "balance") != oldValue ||
      reader.get("u", "added") || !reader.get("t", "b")) return 10;
  reader.commit();
  try { conflict.commit(); return 11; } catch (const std::runtime_error&) {}
  auto latest = r.beginSnapshot(names);
  if (latest.get("u", "balance") != newValue || latest.get("t", "a") != newValue) return 12;
  try { tx.commit(); return 6; } catch (const std::logic_error&) {}
  latest.rollback();
  auto history = r.beginSnapshot(names);
  auto left = r.beginSnapshot(names);
  auto right = r.beginSnapshot(names);
  left.put("u", "left", oldValue);
  right.put("u", "right", newValue);
  std::barrier start(2);
  auto worker = std::async(std::launch::async, [&] {
    start.arrive_and_wait();
    left.commit();
  });
  start.arrive_and_wait();
  right.commit();
  worker.get();
  if (r.get("u", "left") != oldValue || r.get("u", "right") != newValue ||
      history.get("u", "left") || history.get("u", "right")) return 13;
  auto dependency = r.beginSnapshot(names);
  if (dependency.get("u", "left") != oldValue) return 14;
  dependency.put("t", "forbidden", newValue);
  r.put("u", "left", newValue);
  r.put("u", "left", oldValue);
  try { dependency.commit(); return 15; } catch (const std::runtime_error&) {}
  if (r.get("t", "forbidden")) return 16;
  auto middle = r.beginSnapshot(names);
  if (!r.erase("u", "left")) return 17;
  r.put("u", "left", newValue);
  if (middle.get("u", "left") != oldValue || history.get("u", "left")) return 18;
  if (!db.renameTable("u", "renamed")) return 19;
  (void)db.createTable("u");
  r.put("u", "balance", oldValue);
  if (middle.get("u", "balance") != newValue || middle.get("u", "left") != oldValue) return 20;
  middle.erase("u", "balance");
  try { middle.commit(); return 21; } catch (const std::runtime_error&) {}
  auto dropped = r.beginSnapshot(names);
  if (!db.dropTable("u") || dropped.get("u", "balance") != oldValue) return 22;
  if (!db.renameTable("renamed", "u")) return 23;
  auto limited = r.beginSnapshot(names, 0);
  auto ranged = r.beginSnapshot(names);
  ranged.put("t", "q1", oldValue);
  ranged.put("t", "q3", newValue);
  if (ranged.range("t", "q1", "q3").size() != 1) return 30;
  r.put("t", "q2", newValue);
  if (ranged.range("t", "q1", "q3").size() != 1) return 31;
  try { ranged.commit(); return 32; } catch (const std::runtime_error&) {}
  if (r.get("t", "q1")) return 33;
  try { (void)limited.get("u", "balance"); return 34; } catch (const std::length_error&) {}
  try { limited.commit(); return 35; } catch (const std::length_error&) {}
  if (!r.erase("t", "q2")) return 36;
  return 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 7;
}
