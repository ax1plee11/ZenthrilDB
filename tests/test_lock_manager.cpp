#include "lock/LockManager.hpp"

#include <cassert>
#include <chrono>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

using namespace zenthrildb;

void test_lock_manager() {
  using namespace std::chrono_literals;

  {
    LockManager locks;
    const auto r = LockResourceId::page(901);
    const TransactionId a{1}, b{2};
    auto outer = locks.acquireGuard(a, r, LockMode::Exclusive);
    {
      auto inner = locks.acquireGuard(a, r, LockMode::Exclusive);
      LockGuard moved;
      moved = std::move(inner);
      assert(!inner.valid());
    }
    assert(locks.holds(a, r));
    assert(!locks.tryAcquire(b, r, LockMode::Exclusive));
    locks.releaseAll(a);
    auto fresh = locks.acquireGuard(a, r, LockMode::Exclusive);
    outer.release();
    assert(locks.holds(a, r));
    fresh.release();
    assert(locks.tryAcquire(b, r, LockMode::Exclusive));
    { auto borrowed = locks.acquireGuard(b, r, LockMode::Shared); }
    assert(locks.holds(b, r, LockMode::Exclusive));
  }

  auto waitForWaiter = [](LockManager& locks, LockResourceId resource) {
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (locks.GetWaitQueueLength(resource) == 0 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
    assert(locks.GetWaitQueueLength(resource) == 1);
  };

  {
    LockManager locks;
    const auto r = LockResourceId::page(903);
    const TransactionId a{1}, b{2};
    assert(!LockGuard(locks, a, r).valid());
    assert(locks.tryAcquire(a, r, LockMode::Exclusive));
    LockGuard adopted(locks, a, r);
    LockGuard queued;
    std::thread waiter([&] { queued = locks.acquireGuard(b, r, LockMode::Exclusive, 2s); });
    waitForWaiter(locks, r);
    adopted.release();
    waiter.join();
    assert(queued.valid() && locks.holds(b, r));
    auto nested = locks.acquireGuard(b, r, LockMode::Shared);
    queued.release();
    assert(locks.holds(b, r, LockMode::Exclusive));
    nested.release();
    assert(locks.activeLockCount() == 0);
  }

  {
    LockManager locks;
    const auto r = LockResourceId::page(902);
    const TransactionId a{1}, b{2}, c{3};
    assert(locks.tryAcquire(a, r, LockMode::Shared));
    bool wrote = true, read = false;
    std::thread writer([&] { wrote = locks.acquire(b, r, LockMode::Exclusive, 500ms); });
    waitForWaiter(locks, r);
    std::thread reader([&] { read = locks.acquire(c, r, LockMode::Shared, 2s); });
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (locks.GetWaitQueueLength(r) < 2 && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(1ms);
    const auto waiting = locks.GetWaitStats().currentWaiters;
    writer.join();
    reader.join();
    assert(!wrote && read);
    assert(waiting == 2 && locks.GetWaitStats().currentWaiters == 0);
    assert(locks.GetWaitQueueLength(r) == 0);
    assert(!locks.upgrade(b, r, 1ms));
    assert(locks.GetWaitStats().totalWaits == 2);
    locks.releaseAll(c);
    assert(locks.upgrade(a, r, 10ms));
  }

  {
    LockManager locks;
    const auto resource = LockResourceId::table(101);
    assert(locks.tryAcquire(TransactionId{1}, resource, LockMode::Shared));
    bool acquired = false;
    std::thread writer([&] { acquired = locks.acquire(TransactionId{2}, resource, LockMode::Exclusive, 2s); });
    waitForWaiter(locks, resource);
    assert(!locks.tryAcquire(TransactionId{3}, resource, LockMode::Shared));
    locks.release(TransactionId{1}, resource);
    writer.join();
    assert(acquired);
    assert(locks.holds(TransactionId{2}, resource, LockMode::Exclusive));
    locks.releaseAll(TransactionId{2});
  }

  {
    LockManager locks;
    const auto resource = LockResourceId::table(102);
    assert(locks.tryAcquire(TransactionId{1}, resource, LockMode::Exclusive));
    bool acquired = true;
    std::thread waiter([&] { acquired = locks.acquire(TransactionId{2}, resource, LockMode::Shared, 2s); });
    waitForWaiter(locks, resource);
    locks.releaseAll(TransactionId{2});
    waiter.join();
    assert(!acquired);
    assert(locks.GetWaitQueueLength(resource) == 0);
    locks.releaseAll(TransactionId{1});
  }

  {
    LockManager locks;
    const auto resource = LockResourceId::table(10);
    assert(locks.tryAcquire(TransactionId{1}, resource, LockMode::Shared));
    assert(locks.tryAcquire(TransactionId{2}, resource, LockMode::Shared));
    assert(!locks.tryAcquire(TransactionId{3}, resource, LockMode::Exclusive));
    assert(locks.activeLockCount(resource) == 2);
    locks.release(TransactionId{1}, resource);
    locks.release(TransactionId{2}, resource);
    assert(locks.tryAcquire(TransactionId{3}, resource, LockMode::Exclusive));
    assert(locks.holds(TransactionId{3}, resource, LockMode::Exclusive));
  }

  {
    LockManager locks;
    const auto resource = LockResourceId::page(99);
    {
      auto guard = locks.acquireGuard(TransactionId{1}, resource, LockMode::Exclusive, 50ms);
      assert(guard.valid());
      assert(!locks.acquire(TransactionId{2}, resource, LockMode::Shared, 10ms));
    }
    assert(locks.acquire(TransactionId{2}, resource, LockMode::Shared, 50ms));
  }

  {
    LockManager locks;
    const auto resource = LockResourceId::metadata(1);
    assert(locks.tryAcquire(TransactionId{1}, resource, LockMode::Shared));
    assert(locks.tryAcquire(TransactionId{1}, resource, LockMode::Exclusive));
    assert(locks.holds(TransactionId{1}, resource, LockMode::Exclusive));
    locks.releaseAll(TransactionId{1});
    assert(locks.activeLockCount() == 0);
  }

  {
    LockManager locks;
    const auto resource = LockResourceId::table(77);
    std::mutex guard;
    std::vector<bool> results;
    std::vector<std::thread> threads;

    for (int i = 0; i < 16; ++i) {
      threads.emplace_back([&, i] {
        const auto acquired = locks.acquire(TransactionId{static_cast<std::uint64_t>(i + 1)},
                                            resource,
                                            LockMode::Shared,
                                            100ms);
        std::lock_guard lock(guard);
        results.push_back(acquired);
      });
    }

    for (auto& thread : threads) {
      thread.join();
    }

    assert(results.size() == 16);
    for (const auto acquired : results) {
      assert(acquired);
    }
    assert(locks.activeLockCount(resource) == 16);
  }


  {
    LockManager locks;
    const auto left = LockResourceId::page(301);
    const auto right = LockResourceId::page(302);
    assert(locks.tryAcquire(TransactionId{31}, left, LockMode::Exclusive));
    assert(locks.tryAcquire(TransactionId{32}, right, LockMode::Exclusive));
    bool firstWaiterAcquired = false;
    std::thread first([&] {
      firstWaiterAcquired = locks.acquire(TransactionId{31}, right, LockMode::Exclusive, 2s);
    });
    waitForWaiter(locks, right);
    const bool secondAcquired = locks.acquire(TransactionId{32}, left, LockMode::Exclusive, 40ms);
    assert(!secondAcquired);
    assert(locks.GetWaitStats().deadlocksDetected >= 1);
    locks.releaseAll(TransactionId{32});
    first.join();
    assert(firstWaiterAcquired);
    locks.releaseAll(TransactionId{31});
    assert(locks.activeLockCount() == 0);
    assert(locks.GetWaitQueueLength(left) == 0);
    assert(locks.GetWaitQueueLength(right) == 0);
  }

  {
    LockManager locks;
    const auto resource = LockResourceId::page(7);
    auto exclusive = locks.acquireGuard(TransactionId{1}, resource, LockMode::Exclusive, 50ms);
    bool acquired = true;
    std::thread waiter([&] {
      acquired = locks.acquire(TransactionId{2}, resource, LockMode::Exclusive, 20ms);
    });
    waiter.join();
    assert(!acquired);
  }
}
