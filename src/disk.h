#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <random>
#include <stdexcept>
#include <vector>

#include "bytes.h"

namespace crashdb {

// Pages and sectors are an eighth of their usual size, so that a handful of rows fills a page.
inline constexpr std::size_t kSectorSize = 64;

struct PowerCut : std::runtime_error {
  PowerCut() : std::runtime_error("the power went out") {}
};

enum class File : std::uint8_t { kData, kLog };

enum class Survival : std::uint8_t { kRandom, kNone, kAll };

// A sector that was written but not synced when the power went out.
struct Leftover {
  File file{};
  std::uint64_t sector = 0;
  bool newest = false;  // the last write survived, otherwise an older version is back
};

// A disk in memory that can lose power.
//
// Writes stay in the disk's cache until sync(). When the power goes, every sector written since
// then ends up as any one of the versions it had, independently of all others. A page can
// therefore be half old and half new, and a later write can survive while an earlier one is lost.
class Disk {
 public:
  // Reads zeros where nothing was ever written.
  void read(File file, std::uint64_t offset, std::span<std::uint8_t> out) const;
  void write(File file, std::uint64_t offset, ByteView bytes);
  void sync(File file);
  std::uint64_t size(File file) const { return of(file).bytes.size(); }

  // Writes and syncs so far.
  std::uint64_t operations() const { return operations_; }

  void cut_power() { power_ = false; }
  // The n-th write or sync from now does not finish. 1 is the next one, 0 cancels.
  void cut_power_after(std::uint64_t n) { cut_at_ = n == 0 ? 0 : operations_ + n; }
  bool has_power() const { return power_; }
  // Decides what the unfinished writes left behind.
  std::vector<Leftover> restore_power(std::mt19937_64& random, Survival = Survival::kRandom);
  bool synced(File file, std::uint64_t sector) const { return !of(file).unsynced.contains(sector); }

 private:
  using Sector = std::array<std::uint8_t, kSectorSize>;

  struct Contents {
    Buffer bytes;  // as the running program sees it
    // Every version of a sector since the last sync. The first one is safe on the disk.
    std::map<std::uint64_t, std::vector<Sector>> unsynced;
  };

  Contents& of(File file) { return files_[static_cast<std::size_t>(file)]; }
  const Contents& of(File file) const { return files_[static_cast<std::size_t>(file)]; }
  bool cut_now();

  std::array<Contents, 2> files_;
  std::uint64_t operations_ = 0;
  std::uint64_t cut_at_ = 0;
  bool power_ = true;
};

}  // namespace crashdb
