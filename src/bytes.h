#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <vector>

namespace crashdb {

using Buffer = std::vector<std::uint8_t>;
using ByteView = std::span<const std::uint8_t>;

// The disk holds something the database could not have written.
struct Corrupt : std::runtime_error {
  using std::runtime_error::runtime_error;
};

template <class T>
T load(const std::uint8_t* from) {
  T value;
  std::memcpy(&value, from, sizeof(T));
  return value;
}

template <class T>
void store(std::uint8_t* to, T value) {
  std::memcpy(to, &value, sizeof(T));
}

template <class T>
void append(Buffer& to, T value) {
  const std::size_t at = to.size();
  to.resize(at + sizeof(T));
  store(to.data() + at, value);
}

inline void append(Buffer& to, ByteView bytes) { to.insert(to.end(), bytes.begin(), bytes.end()); }

// Reads values one after another and refuses to run past the end.
class Reader {
 public:
  explicit Reader(ByteView bytes) : bytes_(bytes) {}

  template <class T>
  T next() {
    return load<T>(next(sizeof(T)).data());
  }
  ByteView next(std::size_t length) {
    if (length > bytes_.size()) {
      throw Corrupt("a stored value is cut short");
    }
    const ByteView result = bytes_.first(length);
    bytes_ = bytes_.subspan(length);
    return result;
  }
  bool done() const { return bytes_.empty(); }

 private:
  ByteView bytes_;
};

inline std::uint32_t crc32(ByteView bytes) {
  static constexpr auto kTable = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
      std::uint32_t value = i;
      for (int bit = 0; bit < 8; ++bit) {
        value = (value >> 1) ^ ((value & 1) != 0 ? 0xEDB88320u : 0u);
      }
      table[i] = value;
    }
    return table;
  }();
  std::uint32_t crc = 0xFFFFFFFFu;
  for (const std::uint8_t byte : bytes) {
    crc = (crc >> 8) ^ kTable[(crc ^ byte) & 0xFF];
  }
  return ~crc;
}

}  // namespace crashdb
