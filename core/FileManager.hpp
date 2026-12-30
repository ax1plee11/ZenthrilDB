#pragma once

#include "storage/DatabaseHeader.hpp"
#include "storage/Page.hpp"
#include "storage/WalIdentity.hpp"
#include "core/DatabaseFileLock.hpp"
#include "storage/WalInstallation.hpp"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <stdexcept>
#include <memory>
#include <atomic>

namespace zenthrildb {

class RecoveryCoordinator;
class SnapshotBaseline;
class DatabaseRuntime;

class PageNotFoundError final : public std::runtime_error {
public:
  PageNotFoundError() : std::runtime_error("Database page is beyond end of file") {}
};

class FileManager {
public:
  FileManager() = default;
  ~FileManager();

  void createDatabase(const std::filesystem::path& path);
  void createDatabase(const std::filesystem::path& path, bool bindWal);
  void openDatabase(const std::filesystem::path& path);
  void closeDatabase();
  // A dependent handle pins OS ownership. Explicit close refuses while it exists.
  [[nodiscard]] std::shared_ptr<DatabaseFileLock> ownership() const {
    std::lock_guard lock(mutex_);
    ensureOpen();
    if (readOnly_ || !processLock_) throw std::logic_error("No writable database ownership");
    return processLock_;
  }
  [[nodiscard]] DatabaseFileLock::Operation operation() const { return DatabaseFileLock::Operation(ownership()); }

  [[nodiscard]] Page readPage(PageId pageId);
  void writePage(const Page& page);
  void flush();
  [[nodiscard]] PageId reservePageId();
  [[nodiscard]] std::uint64_t physicalPageCount() const;
  void verifyPhysicalLayout() const;
  void restoreHeaderImage(const std::array<Byte, DatabaseHeader::serializedSize()>& image, bool truncateTail);
  void markFailed() noexcept { failed_ = true; }
  void ensureUsable() const { std::lock_guard lock(mutex_); ensureOpen(); }
  [[nodiscard]] std::uint64_t pageGeneration() const {
    std::lock_guard lock(mutex_);
    ensureOpen();
    return pageGeneration_;
  }

  [[nodiscard]] const DatabaseHeader& header() const noexcept { return header_; }
  [[nodiscard]] const std::optional<WalIdentity>& walIdentity() const noexcept { return walIdentity_; }
  [[nodiscard]] std::optional<std::uint64_t> recoverySnapshotBoundary() const noexcept { return recoverySnapshotBoundary_; }
  [[nodiscard]] bool isOpen() const { std::lock_guard lock(mutex_); return fileStream_.is_open(); }

private:
  friend class RecoveryCoordinator;
  friend class SnapshotBaseline;
  friend class DatabaseRuntime;
  void openReadOnly(const std::filesystem::path& path);
  [[nodiscard]] static std::optional<WalInstallation> resolveInstallation(const std::filesystem::path& path);
  struct PhysicalLayout {
    std::uint64_t completePages;
    bool hasPartialPage;
  };
  [[nodiscard]] PhysicalLayout physicalLayout() const;
  void ensureOpen() const;
  [[nodiscard]] std::optional<DatabaseFileLock::Operation> accessOperation() const;
  void writeHeader();
  void readHeader();
  void readIdentity();
  static std::streamoff pageOffset(PageId pageId) noexcept;

  mutable std::recursive_mutex mutex_;
  std::fstream fileStream_;
  std::filesystem::path path_;
  std::shared_ptr<DatabaseFileLock> processLock_;
  std::shared_ptr<DatabaseFileLock> installationLock_;
  DatabaseHeader header_{};
  std::optional<WalIdentity> walIdentity_;
  std::optional<std::uint64_t> recoverySnapshotBoundary_;
  std::atomic<bool> failed_{false};
  std::uint64_t pageGeneration_{};
  bool readOnly_{false};
};

} // namespace zenthrildb
