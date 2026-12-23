#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "bytes.h"
#include "log.h"

namespace crashdb {

inline constexpr std::size_t kPageSize = 512;

enum class PageType : std::uint8_t { kFree, kMeta, kLeaf, kInterior };

// Every page starts with the same 16 bytes:
//   0 checksum   4 type   6 cell count   8 start of the cells   10 unused bytes between cells
//   12 link: next leaf, leftmost child, or next free page
struct Page {
  std::array<std::uint8_t, kPageSize> bytes{};

  PageType type() const { return static_cast<PageType>(bytes[4]); }
  PageId link() const { return load<PageId>(bytes.data() + 12); }
  void set_type(PageType type) { bytes[4] = static_cast<std::uint8_t>(type); }
  void set_link(PageId link) { store(bytes.data() + 12, link); }

  friend bool operator==(const Page&, const Page&) = default;
};

// A B+ tree node in a page. Behind the header is a sorted list of 2-byte slots, each with the
// place of a cell. The cells fill the page from its end towards the slots.
//   leaf cell: key, value length, value       interior cell: key, child with keys >= key
class Node {
 public:
  static constexpr std::size_t kHeader = 16;
  static constexpr std::size_t kSlot = 2;
  static constexpr std::size_t kCapacity = kPageSize - kHeader;
  // At least four cells fit in a page. Splitting then always leaves both halves over kMinUsed.
  static constexpr std::size_t kMaxValue = kCapacity / 4 - kSlot - 10;
  static constexpr std::size_t kMinUsed = kCapacity / 3;

  explicit Node(Page& page) : page_(page) {}

  void format(PageType type, PageId link) {
    page_ = Page{};
    page_.set_type(type);
    page_.set_link(link);
    set_cells_start(kPageSize);
  }

  bool leaf() const { return page_.type() == PageType::kLeaf; }
  std::size_t count() const { return u16(6); }
  std::size_t free() const { return gap() + u16(10); }
  std::size_t used() const { return kCapacity - free(); }

  std::int64_t key(std::size_t i) const { return load<std::int64_t>(cell(i)); }
  ByteView value(std::size_t i) const {
    return {cell(i) + 10, load<std::uint16_t>(cell(i) + 8)};
  }
  // Child 0 is the link in the header, child i belongs to key i - 1.
  PageId child(std::size_t i) const {
    return i == 0 ? page_.link() : load<PageId>(cell(i - 1) + 8);
  }
  ByteView bytes(std::size_t i) const {
    return {cell(i), leaf() ? 10u + load<std::uint16_t>(cell(i) + 8) : 12u};
  }

  // The first cell whose key is not smaller.
  std::size_t lower_bound(std::int64_t key) const {
    std::size_t low = 0;
    std::size_t high = count();
    while (low < high) {
      const std::size_t middle = (low + high) / 2;
      this->key(middle) < key ? low = middle + 1 : high = middle;
    }
    return low;
  }
  // Which child to follow for a key.
  std::size_t child_for(std::int64_t key) const {
    const std::size_t i = lower_bound(key);
    return i < count() && this->key(i) == key ? i + 1 : i;
  }

  bool fits(ByteView cell) const { return cell.size() + kSlot <= free(); }

  void insert(std::size_t i, ByteView cell) {
    if (cell.size() + kSlot > gap()) {
      compact();
    }
    const std::size_t at = u16(8) - cell.size();
    std::ranges::copy(cell, page_.bytes.begin() + static_cast<std::ptrdiff_t>(at));
    std::uint8_t* slots = page_.bytes.data() + kHeader;
    std::memmove(slots + (i + 1) * kSlot, slots + i * kSlot, (count() - i) * kSlot);
    store(slots + i * kSlot, static_cast<std::uint16_t>(at));
    set_cells_start(at);
    set_u16(6, count() + 1);
  }

  void erase(std::size_t i) {
    set_u16(10, u16(10) + bytes(i).size());
    std::uint8_t* slots = page_.bytes.data() + kHeader;
    std::memmove(slots + i * kSlot, slots + (i + 1) * kSlot, (count() - i - 1) * kSlot);
    set_u16(6, count() - 1);
  }

  // Only for a value of the same length.
  void overwrite(std::size_t i, ByteView value) {
    std::ranges::copy(value, page_.bytes.data() + u16(kHeader + i * kSlot) + 10);
  }
  void set_key(std::size_t i, std::int64_t key) {
    store(page_.bytes.data() + u16(kHeader + i * kSlot), key);
  }

 private:
  std::uint16_t u16(std::size_t at) const { return load<std::uint16_t>(page_.bytes.data() + at); }
  void set_u16(std::size_t at, std::size_t value) {
    store(page_.bytes.data() + at, static_cast<std::uint16_t>(value));
  }
  void set_cells_start(std::size_t at) { set_u16(8, at); }
  const std::uint8_t* cell(std::size_t i) const {
    return page_.bytes.data() + u16(kHeader + i * kSlot);
  }
  std::size_t gap() const { return u16(8) - kHeader - count() * kSlot; }

  // Moves the cells together, so that all free space is in the gap.
  void compact() {
    Page copy = page_;
    const Node old(copy);
    format(old.leaf() ? PageType::kLeaf : PageType::kInterior, copy.link());
    for (std::size_t i = 0; i < old.count(); ++i) {
      insert(i, old.bytes(i));
    }
  }

  Page& page_;
};

inline Buffer leaf_cell(std::int64_t key, ByteView value) {
  Buffer cell;
  append(cell, key);
  append(cell, static_cast<std::uint16_t>(value.size()));
  append(cell, value);
  return cell;
}

inline Buffer interior_cell(std::int64_t key, PageId child) {
  Buffer cell;
  append(cell, key);
  append(cell, child);
  return cell;
}

}  // namespace crashdb
