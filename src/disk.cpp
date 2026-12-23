#include "disk.h"

#include <algorithm>

namespace crashdb {

void Disk::read(File file, std::uint64_t offset, std::span<std::uint8_t> out) const {
  if (!power_) {
    throw PowerCut();
  }
  const Buffer& bytes = of(file).bytes;
  std::ranges::fill(out, std::uint8_t{0});
  if (offset < bytes.size()) {
    const std::size_t length = std::min(out.size(), bytes.size() - static_cast<std::size_t>(offset));
    std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(offset), length, out.begin());
  }
}

void Disk::write(File file, std::uint64_t offset, ByteView data) {
  const bool cut = cut_now();
  if (data.empty()) {
    return;
  }
  Contents& contents = of(file);
  const std::uint64_t first = offset / kSectorSize;
  const std::uint64_t last = (offset + data.size() - 1) / kSectorSize;
  const auto end = static_cast<std::size_t>((last + 1) * kSectorSize);
  if (contents.bytes.size() < end) {
    contents.bytes.resize(end);
  }
  const auto sector = [&](std::uint64_t index) {
    Sector copy;
    std::copy_n(contents.bytes.begin() + static_cast<std::ptrdiff_t>(index * kSectorSize),
                kSectorSize, copy.begin());
    return copy;
  };
  for (std::uint64_t i = first; i <= last; ++i) {
    std::vector<Sector>& versions = contents.unsynced[i];
    if (versions.empty()) {
      versions.push_back(sector(i));
    }
  }
  std::ranges::copy(data, contents.bytes.begin() + static_cast<std::ptrdiff_t>(offset));
  for (std::uint64_t i = first; i <= last; ++i) {
    contents.unsynced[i].push_back(sector(i));
  }
  if (cut) {
    throw PowerCut();
  }
}

void Disk::sync(File file) {
  if (cut_now()) {
    throw PowerCut();
  }
  of(file).unsynced.clear();
}

std::vector<Leftover> Disk::restore_power(std::mt19937_64& random, Survival survival) {
  std::vector<Leftover> leftovers;
  for (const File file : {File::kData, File::kLog}) {
    Contents& contents = of(file);
    for (const auto& [index, versions] : contents.unsynced) {
      const std::size_t kept = survival == Survival::kNone  ? 0
                               : survival == Survival::kAll ? versions.size() - 1
                                                            : random() % versions.size();
      std::ranges::copy(versions[kept], contents.bytes.begin() +
                                            static_cast<std::ptrdiff_t>(index * kSectorSize));
      leftovers.push_back({.file = file, .sector = index, .newest = kept + 1 == versions.size()});
    }
    contents.unsynced.clear();
  }
  cut_at_ = 0;
  power_ = true;
  return leftovers;
}

bool Disk::cut_now() {
  if (!power_) {
    throw PowerCut();
  }
  ++operations_;
  if (operations_ == cut_at_) {
    power_ = false;
  }
  return !power_;
}

}  // namespace crashdb
