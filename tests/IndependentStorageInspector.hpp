#pragma once

// Test oracle: deliberately parses persisted bytes without any storage manager,
// production serializer, BinaryIO helper, or production checksum implementation.
// inspect() is for a closed, recovered physical database, not a live writer or
// an installation-selector alias. It does not establish cryptographic authenticity.
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace stage8 {
using Bytes = std::vector<std::uint8_t>;
struct Snapshot {
  std::map<std::string, std::map<std::string, Bytes>> tables;
  std::set<std::uint32_t> freeIds;
  std::set<std::uint32_t> occupiedIds;
  std::uint64_t totalPages{};
  bool operator==(const Snapshot&) const = default;
};

namespace independent {
inline void require(bool condition, const char* reason) {
  if (!condition) throw std::runtime_error(std::string("Independent storage inspector: ") + reason);
}
inline Bytes read(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  require(static_cast<bool>(input), "file cannot be opened");
  const auto size = input.tellg();
  require(size >= 0 && size <= 512 * 1024 * 1024, "test fixture exceeds read limit");
  Bytes bytes(static_cast<std::size_t>(size));
  input.seekg(0);
  if (!bytes.empty()) input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  require(static_cast<bool>(input), "short file read");
  return bytes;
}
inline std::uint64_t number(std::span<const std::uint8_t> bytes, std::size_t offset, std::size_t width = 4) {
  require(width <= 8 && offset <= bytes.size() && width <= bytes.size() - offset, "integer exceeds bounds");
  std::uint64_t result{};
  for (std::size_t i = 0; i < width; ++i) result |= std::uint64_t(bytes[offset + i]) << (8 * i);
  return result;
}
inline std::uint32_t crc(std::span<const std::uint8_t> bytes,
                         std::size_t zeroStart = static_cast<std::size_t>(-1), std::size_t zeroCount = 0) {
  // A table-based implementation, independent of production's bit-at-a-time CRC.
  static const auto table = [] {
    std::array<std::uint32_t, 256> entries{};
    for (std::uint32_t i = 0; i != 256; ++i) {
      auto value = i;
      for (unsigned bit = 0; bit != 8; ++bit) value = value & 1 ? (value >> 1) ^ 0xedb88320u : value >> 1;
      entries[i] = value;
    }
    return entries;
  }();
  std::uint32_t value = 0xffffffffu;
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    const auto octet = i >= zeroStart && i - zeroStart < zeroCount ? 0u : bytes[i];
    value = (value >> 8) ^ table[(value ^ octet) & 255u];
  }
  return value ^ 0xffffffffu;
}
inline std::string text(std::span<const std::uint8_t> bytes, std::size_t offset, std::size_t length) {
  require(offset <= bytes.size() && length <= bytes.size() - offset, "text exceeds bounds");
  return std::string(reinterpret_cast<const char*>(bytes.data() + offset), length);
}
inline void checkHeader(std::span<const std::uint8_t> bytes) {
  require(bytes.size() == 48 && number(bytes, 0) == 0x5a444231 && number(bytes, 4) == 1 &&
          number(bytes, 8) == 8192 && crc(bytes, 44, 4) == number(bytes, 44), "database header or CRC");
}
inline void checkPage(std::span<const std::uint8_t> page, std::uint32_t id) {
  require(page.size() == 8192 && number(page, 0) == id, "physical page slot/id mismatch");
  const auto type = number(page, 4), version = number(page, 16);
  require(type >= 1 && type <= 6 && (version == 1 || version == 2), "page type/version");
  require(number(page, 12) <= (version == 1 ? 8172u : 8164u), "page used length");
  require(crc(page, 8, 4) == number(page, 8), "page CRC");
}
struct WalResult { std::uint64_t lastLsn{}; };
inline WalResult checkWal(std::span<const std::uint8_t> wal, std::span<const std::uint8_t> header,
                          std::span<const std::uint8_t> identityPage) {
  require(wal.size() >= 60 && number(wal, 0) == 0x4942445a && number(wal, 8) == 60,
          "missing/truncated WAL identity");
  const auto version = number(wal, 4);
  require(version >= 1 && version <= 3 && number(wal, 28) == (version == 1 ? 0 : version == 2 ? 1 : 3) &&
          crc(wal.first(56)) == number(wal, 56), "WAL identity flags/CRC");
  require(std::equal(wal.begin() + 32, wal.begin() + 48, header.begin() + 28), "database/WAL UUID mismatch");
  require(std::any_of(wal.begin() + 12, wal.begin() + 28, [](auto b) { return b != 0; }) &&
          std::any_of(wal.begin() + 32, wal.begin() + 48, [](auto b) { return b != 0; }), "zero WAL identity");
  require(number(identityPage, 4) == 1 && number(identityPage, 12) == 60 && number(identityPage, 16) == 2 &&
          std::equal(wal.begin(), wal.begin() + 60, identityPage.begin() + 20), "page 0/WAL generation mismatch");
  std::map<std::uint64_t, std::pair<unsigned, std::uint64_t>> transactions;
  auto previous = version == 3 ? number(wal, 48, 8) : 0;
  std::size_t position = 60;
  while (position < wal.size()) {
    require(wal.size() - position >= 36, "truncated WAL frame header");
    const auto frameHeader = wal.subspan(position, 36);
    const auto length = number(frameHeader, 28);
    require(length <= 64 * 1024 * 1024 && length <= wal.size() - position - 36, "truncated/oversized WAL payload");
    const auto frame = wal.subspan(position, 36 + static_cast<std::size_t>(length));
    const auto lsn = number(frame, 12, 8), type = number(frame, 8);
    require(number(frame, 0) == 0x5a57414c && number(frame, 4) == 1 && type >= 1 && type <= 14 &&
            lsn != 0 && lsn == previous + 1 && crc(frame, 32, 4) == number(frame, 32), "WAL frame header/CRC/LSN");
    if (version == 3 && position == 60) require(type == 14, "reduced WAL must start at checkpoint anchor");
    const auto payload = frame.subspan(36);
    if (type >= 9 && type <= 13) {
      require(payload.size() >= 12 && number(payload, 0) == 1, "transaction payload version/length");
      const auto tx = number(payload, 4, 8);
      require(tx != 0, "zero transaction ID");
      if (type == 9) {
        require(payload.size() == 12 && !transactions.contains(tx), "duplicate BEGIN/transaction ID");
        transactions.emplace(tx, std::pair<unsigned, std::uint64_t>{0, 0});
      } else {
        require(transactions.contains(tx) && transactions.at(tx).first == 0, "transaction record outside active transaction");
        auto& state = transactions.at(tx);
        if (type == 10 || type == 11) {
          require(payload.size() == 12, "COMMIT/ABORT payload length");
          state.first = type == 10 ? 1u : 2u;
        } else if (type == 12) {
          require(payload.size() == 28 + 2 * 8192 && number(payload, 16, 8) == state.second &&
                  number(payload, 24) == 2, "page-image transaction chain/length");
          const auto id = static_cast<std::uint32_t>(number(payload, 12));
          checkPage(payload.subspan(28, 8192), id);
          require(number(payload, 28 + 16) == 2, "before-image format version");
          const auto after = payload.subspan(28 + 8192, 8192);
          checkPage(after, id);
          require(number(after, 16) == 2 && number(after, 8184, 8) == lsn, "after-image LSN");
          state.second = lsn;
        } else {
          require(payload.size() == 20 + 2 * 48 && number(payload, 12, 8) == state.second, "header-image transaction chain/length");
          checkHeader(payload.subspan(20, 48)); checkHeader(payload.subspan(68, 48));
          require(std::equal(payload.begin() + 48, payload.begin() + 64, header.begin() + 28) &&
                  std::equal(payload.begin() + 96, payload.begin() + 112, header.begin() + 28), "header-image UUID");
          state.second = lsn;
        }
      }
    } else if (type == 14) {
      require(payload.size() == 52 && number(payload, 0) == 1 && number(payload, 36, 8) < lsn &&
              std::equal(payload.begin() + 4, payload.begin() + 20, wal.begin() + 32) &&
              std::any_of(payload.begin() + 20, payload.begin() + 36, [](auto b) { return b != 0; }), "checkpoint identity/boundary");
      // Snapshots retain historical checkpoints from previous generations.
      // Only the first anchor of a reduced WAL belongs to the new generation.
      if (version == 3 && position == 60)
        require(std::equal(payload.begin() + 20, payload.begin() + 36, wal.begin() + 12) &&
                number(payload, 36, 8) == number(wal, 48, 8), "reduced checkpoint generation/boundary");
    }
    previous = lsn;
    position += frame.size();
  }
  return {previous};
}
} // namespace independent

inline Snapshot inspect(const std::filesystem::path& database) {
  using namespace independent;
  const auto data = read(database);
  require(data.size() >= 48, "short database header");
  const std::span<const std::uint8_t> all(data);
  const auto header = all.first(48);
  checkHeader(header);
  Snapshot result;
  result.totalPages = number(header, 12, 8);
  require(result.totalPages >= 4 && result.totalPages <= (data.size() - 48) / 8192 &&
          data.size() - 48 == result.totalPages * 8192, "header/physical file extent mismatch");
  const auto page = [&](std::uint32_t id) {
    require(id < result.totalPages, "page reference outside file");
    return all.subspan(48 + std::size_t{id} * 8192, 8192);
  };
  for (std::uint64_t id = 0; id < result.totalPages; ++id) checkPage(page(static_cast<std::uint32_t>(id)), static_cast<std::uint32_t>(id));
  auto walPath = database; walPath.replace_extension(".wal");
  const auto wal = read(walPath);
  const auto lastLsn = checkWal(wal, header, page(0)).lastLsn;
  for (std::uint64_t id = 0; id < result.totalPages; ++id) {
    const auto physical = page(static_cast<std::uint32_t>(id));
    if (number(physical, 16) == 2) require(number(physical, 8184, 8) <= lastLsn, "page LSN beyond WAL");
  }

  struct DirectoryEntry { std::uint32_t type, status; std::string owner; };
  std::map<std::uint32_t, DirectoryEntry> directory;
  std::set<std::uint32_t> continuationIds;
  std::uint32_t directoryId = 2;
  for (;;) {
    const auto physical = page(directoryId), payload = physical.subspan(20, number(physical, 16) == 2 ? 8164 : 8172);
    require(number(physical, 4) == 1, "directory page type");
    const auto version = number(payload, 0), count = number(payload, 4);
    require(version == 1 || version == 2, "directory format version");
    const std::size_t start = version == 1 ? 8 : 12;
    require(count <= (payload.size() - start) / 88, "directory count outside payload");
    if (version == 2) require(number(physical, 16) == 2 && number(physical, 12) == 12 + count * 88, "directory chunk length");
    for (std::size_t i = 0; i < count; ++i) {
      const auto entry = payload.subspan(start + i * 88, 88);
      const auto id = static_cast<std::uint32_t>(number(entry, 0));
      require(id >= 4 && id < result.totalPages && number(entry, 20) <= 64, "directory ID/owner length");
      DirectoryEntry decoded{static_cast<std::uint32_t>(number(entry, 4)), static_cast<std::uint32_t>(number(entry, 16)), text(entry, 24, static_cast<std::size_t>(number(entry, 20)))};
      require(decoded.type >= 1 && decoded.type <= 6 && decoded.status <= 3 && directory.emplace(id, decoded).second,
              "directory type/status/duplicate ID");
    }
    const auto next = version == 2 ? static_cast<std::uint32_t>(number(payload, 8)) : 0;
    if (!next) break;
    require(next >= 4 && next > directoryId && next < result.totalPages && continuationIds.insert(next).second,
            "directory continuation cycle/range");
    directoryId = next;
  }

  const auto freePage = page(3), freePayload = freePage.subspan(20);
  const auto freeVersion = number(freePayload, 0), freeCount = number(freePayload, 4);
  require(number(freePage, 4) == 4 && freeCount <= 2039 &&
          ((freeVersion == 0 && freeCount == 0 && number(freePage, 12) == 0) ||
           (freeVersion == 1 && number(freePage, 12) == 8 + freeCount * 4)), "free-list header/count/length");
  for (std::size_t i = 0; i < freeCount; ++i) {
    const auto id = static_cast<std::uint32_t>(number(freePayload, 8 + 4 * i));
    require(id >= 4 && id < result.totalPages && result.freeIds.insert(id).second &&
            !continuationIds.contains(id) && number(page(id), 4) == 4, "free-list duplicate/reserved/occupied ID");
  }
  for (std::uint64_t id64 = 4; id64 < result.totalPages; ++id64) {
    const auto id = static_cast<std::uint32_t>(id64), type = static_cast<std::uint32_t>(number(page(id), 4));
    if (continuationIds.contains(id)) { require(type == 1 && !directory.contains(id), "continuation exposed as user page"); continue; }
    if (result.freeIds.contains(id)) {
      if (directory.contains(id)) require(directory.at(id).type == 4 && directory.at(id).status == 0 && directory.at(id).owner.empty(), "free-list/catalog disagreement");
      continue;
    }
    if (type == 6 && !directory.contains(id)) { result.occupiedIds.insert(id); continue; } // standalone reservation
    require(directory.contains(id) && directory.at(id).status == 2 && directory.at(id).type == type && type != 4 && type != 1,
            "orphan physical page / catalog and free-list disagree");
    result.occupiedIds.insert(id);
  }

  const auto metadata = page(1), catalog = metadata.subspan(20);
  require(number(metadata, 4) == 1 && number(catalog, 0) == 1 && number(metadata, 12) == 8164,
          "metadata page/type/version/length");
  const auto count = number(catalog, 12);
  require(count <= (8164 - 16) / 128, "table count outside catalog");
  std::set<std::uint64_t> tableIds;
  std::set<std::uint32_t> reachable;
  for (std::size_t i = 0; i < count; ++i) {
    const auto table = catalog.subspan(16 + i * 128, 128);
    const auto root = static_cast<std::uint32_t>(number(table, 12));
    const auto nameLength = number(table, 44);
    require(number(table, 0) == 1 && number(table, 4, 8) != 0 && nameLength != 0 && nameLength <= 64 &&
            tableIds.insert(number(table, 4, 8)).second, "table version/ID/name");
    const auto name = text(table, 48, static_cast<std::size_t>(nameLength));
    require(result.tables.emplace(name, std::map<std::string, Bytes>{}).second && directory.contains(root) &&
            directory.at(root).status == 2 && directory.at(root).type == 2 && directory.at(root).owner == name &&
            reachable.insert(root).second, "duplicate table/root or catalog root disagreement");
    const auto rootPage = page(root);
    require(number(rootPage, 4) == 2, "table root physical type");
    std::uint32_t recordId = 0;
    const auto used = number(rootPage, 12);
    const auto format = number(rootPage, 20);
    std::vector<std::uint32_t> indexed;
    std::map<std::string, std::uint32_t> live;
    if (used) {
      require(used >= 8 && used <= 8164 && used % 4 == 0, "table root length");
      const auto readLeaf = [&](auto bytes) {
        const auto size = number(bytes, 12);
        require(size >= 8 && size <= 8 + 4 * 192 && size % 4 == 0, "leaf size");
        for (std::size_t offset = 8; offset < size; offset += 4)
          indexed.push_back(static_cast<std::uint32_t>(number(bytes, 20 + offset)));
      };
      if (format == 0x34544252 || format == 0x32544252) readLeaf(rootPage);
      else if (format == 0x33544252) {
        require(used >= 16, "branch without children");
        for (std::size_t offset = 8; offset < used; offset += 4) {
          const auto id = static_cast<std::uint32_t>(number(rootPage, 20 + offset));
          require(directory.contains(id) && directory.at(id).type == 3 && directory.at(id).owner == name &&
                  reachable.insert(id).second, "invalid index child");
          const auto child = page(id);
          require(number(child, 20) == 0x31465042 && number(child, 24) == root &&
                  number(child, 12) >= 8 + 96 * 4, "leaf header");
          readLeaf(child);
        }
      } else require(used == 8 && format == 0x31544252, "table root encoding");
      recordId = static_cast<std::uint32_t>(number(rootPage, 24));
    }
    while (recordId) {
      require(directory.contains(recordId) && directory.at(recordId).status == 2 && directory.at(recordId).type == 5 &&
              directory.at(recordId).owner == name && reachable.insert(recordId).second, "record orphan/owner/cycle/shared page");
      const auto record = page(recordId), payload = record.subspan(20);
      const auto keyLength = number(payload, 12), valueLength = number(payload, 16), flags = number(payload, 20);
      require(number(record, 4) == 5 && number(payload, 0) == 0x31434552 && number(payload, 8) == 1 &&
              keyLength != 0 && keyLength <= 8164 - 24 && valueLength <= 8164 - 24 - keyLength &&
              number(record, 12) == 24 + keyLength + valueLength && flags <= 1, "record header/length/flags");
      const auto key = text(payload, 24, static_cast<std::size_t>(keyLength));
      if (flags == 0) {
        live.emplace(key, recordId);
        const auto value = payload.subspan(24 + static_cast<std::size_t>(keyLength), static_cast<std::size_t>(valueLength));
        require(result.tables.at(name).emplace(key, Bytes(value.begin(), value.end())).second, "duplicate live record key");
      }
      recordId = static_cast<std::uint32_t>(number(payload, 4));
    }
    if (used && format != 0x31544252) {
      require(indexed.size() == live.size(), "wrong index cardinality");
      std::size_t position = 0;
      for (const auto& row : live) require(indexed[position++] == row.second, "incorrect indexed record");
    }
  }
  for (const auto& [id, entry] : directory) {
    if (entry.status == 2 && (entry.type == 2 || entry.type == 3 || entry.type == 5))
      require(reachable.contains(id) && result.tables.contains(entry.owner), "unreachable allocated table/record page");
  }
  return result;
}
} // namespace stage8
