#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>

#include "disk.h"
#include "log.h"
#include "page.h"

namespace crashdb {

enum class EventKind : std::uint8_t {
  kReadPage,    // disk to cache
  kWritePage,   // cache to disk
  kSyncData,
  kLogRecord,
  kSyncLog,
  kCheckpoint,
  kSplit,       // `page` gave half of its cells to `other`
  kMerge,       // `page` took all cells of `other`
  kBalance,     // `page` and `other` share their cells evenly
  kRedo,
  kUndo,
};

struct Event {
  EventKind kind{};
  PageId page = 0;
  PageId other = 0;
  Lsn lsn = 0;
};

using Listener = std::function<void(const Event&)>;

struct Recovery {
  std::size_t records = 0;   // found in the log
  std::size_t redone = 0;    // changes applied again
  std::size_t undone = 0;    // changes of the unfinished transaction taken back
  TxnId unfinished = 0;      // the transaction that the power cut interrupted, or 0
};

struct Options {
  std::size_t cache_pages = 16;
  // Pages go to the disk and the log starts over once it is this long.
  std::uint64_t checkpoint_bytes = 16 * 1024;
};

// Pages, a cache for them, and transactions. One transaction runs at a time.
//
// Rules that make a power cut harmless:
//   1. A changed page is written only after the log records of its changes are synced.
//   2. A transaction has committed once its commit record is synced. Its pages can wait.
//   3. The first change to a page after a checkpoint puts a copy of the whole page in the log, so
//      recovery never relies on a page that may be half written.
//   4. The log starts over only after all pages are synced, and never during a transaction.
class Pager {
 public:
  // Repairs what a power cut left behind.
  Pager(Disk& disk, Options options, Listener listener = {});

  // True until the first transaction has set up the database with format().
  bool empty();
  void format();

  void begin();
  void commit();
  void rollback();
  bool in_transaction() const { return in_transaction_; }
  // For taking back a part of a transaction. Returns the number of changes undone.
  Lsn savepoint() const { return last_; }
  std::size_t rollback_to(Lsn savepoint);

  Page read(PageId id);
  // While one of these exists, read() leaves the cache and the disk alone. For looking at the
  // database without changing what there is to see.
  class Quiet {
   public:
    explicit Quiet(Pager& pager) : pager_(pager), before_(pager.quiet_) { pager.quiet_ = true; }
    ~Quiet() { pager_.quiet_ = before_; }
    Quiet(const Quiet&) = delete;
    Quiet& operator=(const Quiet&) = delete;

   private:
    Pager& pager_;
    bool before_;
  };
  // `change` gets the page and modifies it. What it changed is logged.
  template <class Change>
  void edit(PageId id, Change change) {
    Page page = fetch(id).page;
    change(page);
    apply(id, page);
  }
  PageId allocate(const Page& content);
  void release(PageId id);
  PageId page_count();

  void checkpoint();
  void report(const Event& event) const {
    if (listener_) {
      listener_(event);
    }
  }

  // Whether a page read from the disk was written completely.
  static bool intact(const Page& page);

  const Recovery& recovery() const { return recovery_; }
  const Log& log() const { return log_; }
  bool cached(PageId id) const { return frames_.contains(id); }
  bool dirty(PageId id) const { return cached(id) && frames_.at(id).dirty; }

 private:
  struct Frame {
    Page page;
    bool dirty = false;
    Lsn lsn = 0;  // of the last change
    std::uint64_t used = 0;
  };

  void recover();
  void redo(const Record& record);
  void apply(PageId id, const Page& after);
  Lsn append(Record record);
  Page load_page(PageId id) const;
  Frame& fetch(PageId id);
  Frame& fresh(PageId id);
  void make_room();
  void write_back(PageId id, Frame& frame);

  Disk& disk_;
  Log log_;
  Options options_;
  Listener listener_;
  Recovery recovery_;

  std::map<PageId, Frame> frames_;
  std::uint64_t clock_ = 0;
  std::set<PageId> imaged_;  // pages that need no further copy in the log

  TxnId next_txn_ = 1;
  bool quiet_ = false;
  bool in_transaction_ = false;
  Lsn last_ = 0;  // the transaction's last record, 0 while it has changed nothing
};

}  // namespace crashdb
