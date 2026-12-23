#pragma once

#include <cstdint>
#include <vector>

#include "bytes.h"
#include "disk.h"

namespace crashdb {

using PageId = std::uint32_t;
using TxnId = std::uint32_t;
// A record's position in everything ever logged. It only grows, and 0 means "none".
using Lsn = std::uint64_t;

enum class RecordType : std::uint8_t { kBegin = 1, kChange, kUndo, kCommit, kRollback };

// What redo starts from before it applies a record's changes to a page.
enum class Base : std::uint8_t {
  kPage,   // the page as the previous records left it
  kZeros,  // an empty page
  kImage,  // the full copy in the record
};

// Bytes of a page that changed. An undo record has no `before`, because it is never undone.
struct Range {
  std::uint16_t offset = 0;
  Buffer before;
  Buffer after;
};

struct Record {
  RecordType type{};
  TxnId txn = 0;
  // The record to undo after this one. An undo record skips the change that it has undone.
  Lsn undo_next = 0;
  PageId page = 0;
  Base base = Base::kPage;
  Buffer image;
  std::vector<Range> ranges;
  Lsn lsn = 0;  // set by append()
};

// The write-ahead log since the last checkpoint. The first sector of its file says at which
// position the log starts, and the records follow.
class Log {
 public:
  explicit Log(Disk& disk) : disk_(disk) {}

  // Finds the records that survived and erases what comes after them. Call it once, first.
  std::vector<Record> open();

  // Adds a record in memory only.
  Lsn append(Record record);
  Record read(Lsn lsn) const;
  std::vector<Record> records() const;
  // Makes the record at `lsn` and all before it survive a power cut. False if they already do.
  bool flush(Lsn lsn);
  bool flush() { return flush(end() - 1); }

  // Forgets all records. The caller has made sure that nobody will need them.
  void restart(TxnId next_txn);

  std::uint64_t size() const { return bytes_.size(); }
  Lsn start() const { return start_; }
  Lsn end() const { return start_ + bytes_.size(); }
  // Records from here on would be lost in a power cut.
  Lsn synced_end() const { return start_ + flushed_; }
  // Transactions before the last checkpoint had smaller numbers.
  TxnId first_txn() const { return first_txn_; }

 private:
  void write_header();

  Disk& disk_;
  Lsn start_ = 1;
  TxnId first_txn_ = 1;
  Buffer bytes_;  // all records since start_
  std::size_t flushed_ = 0;
};

}  // namespace crashdb
