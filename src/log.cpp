#include "log.h"

#include <algorithm>
#include <optional>

namespace crashdb {
namespace {

constexpr std::uint64_t kMagic = 0x31474F4C48535243;  // "CRSHLOG1"
constexpr std::size_t kHeaderSize = 8 + 8 + 4;        // magic, start, first transaction
constexpr std::size_t kRecordPrefix = 4 + 4;          // checksum, length

Buffer encode(const Record& record) {
  Buffer out(kRecordPrefix);
  append(out, record.lsn);
  append(out, record.type);
  append(out, record.txn);
  append(out, record.undo_next);
  if (record.type == RecordType::kChange || record.type == RecordType::kUndo) {
    append(out, record.page);
    append(out, record.base);
    append(out, static_cast<std::uint16_t>(record.image.size()));
    append(out, ByteView(record.image));
    append(out, static_cast<std::uint16_t>(record.ranges.size()));
    for (const Range& range : record.ranges) {
      append(out, range.offset);
      append(out, static_cast<std::uint16_t>(range.after.size()));
      append(out, ByteView(range.after));
      if (record.type == RecordType::kChange) {
        append(out, ByteView(range.before));
      }
    }
  }
  store(out.data() + 4, static_cast<std::uint32_t>(out.size()));
  store(out.data(), crc32(ByteView(out).subspan(4)));
  return out;
}

Buffer copy(ByteView bytes) { return {bytes.begin(), bytes.end()}; }

// Nothing if no complete record with this position starts here.
std::optional<Record> decode(ByteView log, Lsn lsn, std::size_t& length) {
  if (log.size() < kRecordPrefix) {
    return std::nullopt;
  }
  length = load<std::uint32_t>(log.data() + 4);
  if (length <= kRecordPrefix || length > log.size()) {
    return std::nullopt;
  }
  if (load<std::uint32_t>(log.data()) != crc32(log.subspan(4, length - 4))) {
    return std::nullopt;
  }
  Reader in(log.subspan(kRecordPrefix, length - kRecordPrefix));
  Record record;
  record.lsn = in.next<Lsn>();
  if (record.lsn != lsn) {
    return std::nullopt;  // from before the last checkpoint
  }
  record.type = in.next<RecordType>();
  record.txn = in.next<TxnId>();
  record.undo_next = in.next<Lsn>();
  if (record.type == RecordType::kChange || record.type == RecordType::kUndo) {
    record.page = in.next<PageId>();
    record.base = in.next<Base>();
    record.image = copy(in.next(in.next<std::uint16_t>()));
    record.ranges.resize(in.next<std::uint16_t>());
    for (Range& range : record.ranges) {
      range.offset = in.next<std::uint16_t>();
      const auto size = in.next<std::uint16_t>();
      range.after = copy(in.next(size));
      if (record.type == RecordType::kChange) {
        range.before = copy(in.next(size));
      }
    }
  }
  return record;
}

// Everything up to the first record that is incomplete. `used` is where that one starts.
std::vector<Record> decode_all(ByteView log, Lsn start, std::size_t& used) {
  std::vector<Record> records;
  std::size_t length = 0;
  while (auto record = decode(log.subspan(used), start + used, length)) {
    records.push_back(std::move(*record));
    used += length;
  }
  return records;
}

}  // namespace

std::vector<Record> Log::open() {
  std::array<std::uint8_t, kSectorSize> header{};
  disk_.read(File::kLog, 0, header);
  if (std::ranges::all_of(header, [](std::uint8_t byte) { return byte == 0; })) {
    write_header();
    return {};
  }
  Reader in(ByteView(header).first(kHeaderSize));
  const bool ours = in.next<std::uint64_t>() == kMagic;
  start_ = in.next<Lsn>();
  first_txn_ = in.next<TxnId>();
  if (!ours || load<std::uint32_t>(header.data() + kHeaderSize) !=
                   crc32(ByteView(header).first(kHeaderSize))) {
    throw Corrupt("the start of the log is damaged");
  }

  Buffer found(static_cast<std::size_t>(disk_.size(File::kLog)) - kSectorSize);
  disk_.read(File::kLog, kSectorSize, found);
  std::size_t used = 0;
  std::vector<Record> records = decode_all(found, start_, used);

  // A lost record may be followed by one that survived. If the next record we write happened to
  // fill the gap exactly, the survivor would count again. So it has to go first.
  const auto rest = found.begin() + static_cast<std::ptrdiff_t>(used);
  if (std::any_of(rest, found.end(), [](std::uint8_t byte) { return byte != 0; })) {
    disk_.write(File::kLog, kSectorSize + used, Buffer(found.size() - used));
    disk_.sync(File::kLog);
  }
  found.resize(used);
  bytes_ = std::move(found);
  flushed_ = used;
  return records;
}

Lsn Log::append(Record record) {
  record.lsn = end();
  crashdb::append(bytes_, ByteView(encode(record)));
  return record.lsn;
}

Record Log::read(Lsn lsn) const {
  std::size_t length = 0;
  if (lsn >= start_ && lsn < end()) {
    if (auto record = decode(ByteView(bytes_).subspan(static_cast<std::size_t>(lsn - start_)), lsn, length)) {
      return std::move(*record);
    }
  }
  throw std::logic_error("no log record at this position");
}

std::vector<Record> Log::records() const {
  std::size_t used = 0;
  return decode_all(bytes_, start_, used);
}

bool Log::flush(Lsn lsn) {
  if (bytes_.empty() || lsn < start_ + flushed_) {
    return false;
  }
  disk_.write(File::kLog, kSectorSize + flushed_, ByteView(bytes_).subspan(flushed_));
  disk_.sync(File::kLog);
  flushed_ = bytes_.size();
  return true;
}

void Log::restart(TxnId next_txn) {
  // The old records can stay in the file: their positions no longer match.
  start_ = end();
  first_txn_ = next_txn;
  bytes_.clear();
  flushed_ = 0;
  write_header();
}

void Log::write_header() {
  Buffer header;
  crashdb::append(header, kMagic);
  crashdb::append(header, start_);
  crashdb::append(header, first_txn_);
  crashdb::append(header, crc32(header));
  static_assert(kHeaderSize + 4 <= kSectorSize, "a sector is written completely or not at all");
  disk_.write(File::kLog, 0, header);
  disk_.sync(File::kLog);
}

}  // namespace crashdb
