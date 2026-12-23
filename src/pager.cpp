#include "pager.h"

#include <algorithm>

namespace crashdb {
namespace {

constexpr PageId kMeta = 0;
constexpr std::uint32_t kMagic = 0x42445243;  // "CRDB"
constexpr std::size_t kMagicAt = 16;
constexpr std::size_t kPageCountAt = 20;
constexpr std::size_t kChecksumSize = 4;

std::uint32_t checksum(const Page& page) {
  return crc32(ByteView(page.bytes).subspan(kChecksumSize));
}

// The bytes that differ. Ranges close to each other are joined, since each one costs 4 bytes.
std::vector<Range> difference(const Page& before, const Page& after) {
  std::vector<Range> ranges;
  std::size_t end = 0;
  for (std::size_t i = kChecksumSize; i < kPageSize; ++i) {
    if (before.bytes[i] == after.bytes[i]) {
      continue;
    }
    if (ranges.empty() || i - end > 4) {
      ranges.push_back({.offset = static_cast<std::uint16_t>(i), .before = {}, .after = {}});
      end = i;
    }
    for (; end <= i; ++end) {
      ranges.back().before.push_back(before.bytes[end]);
      ranges.back().after.push_back(after.bytes[end]);
    }
  }
  return ranges;
}

void write_ranges(Page& page, const std::vector<Range>& ranges) {
  for (const Range& range : ranges) {
    if (range.offset + range.after.size() > kPageSize) {
      throw Corrupt("a log record changes bytes outside of its page");
    }
    std::ranges::copy(range.after, page.bytes.begin() + range.offset);
  }
}

}  // namespace

Pager::Pager(Disk& disk, Options options, Listener listener)
    : disk_(disk), log_(disk), options_(options), listener_(std::move(listener)) {
  options_.cache_pages = std::max<std::size_t>(options_.cache_pages, 1);
  recover();
}

void Pager::recover() {
  const std::vector<Record> records = log_.open();
  next_txn_ = log_.first_txn();
  recovery_.records = records.size();

  // Redo everything, also what will be undone: undoing expects the pages as they were.
  for (const Record& record : records) {
    next_txn_ = std::max(next_txn_, record.txn + 1);
    switch (record.type) {
      case RecordType::kBegin:
        recovery_.unfinished = record.txn;
        last_ = record.lsn;
        break;
      case RecordType::kChange:
      case RecordType::kUndo:
        redo(record);
        last_ = record.lsn;
        break;
      case RecordType::kCommit:
      case RecordType::kRollback:
        recovery_.unfinished = 0;
        last_ = 0;
        break;
    }
  }
  if (recovery_.unfinished != 0) {
    --next_txn_;  // it is the last one, and the records below still belong to it
    in_transaction_ = true;
    recovery_.undone = rollback_to(0);
    rollback();
  }
  checkpoint();
}

void Pager::redo(const Record& record) {
  Frame& frame = record.base == Base::kPage ? fetch(record.page) : fresh(record.page);
  if (record.base != Base::kPage) {
    imaged_.insert(record.page);
  }
  if (record.base == Base::kImage) {
    if (record.image.size() != kPageSize) {
      throw Corrupt("a page in the log has the wrong size");
    }
    std::ranges::copy(record.image, frame.page.bytes.begin());
  }
  write_ranges(frame.page, record.ranges);
  frame.dirty = true;
  frame.lsn = record.lsn;
  ++recovery_.redone;
  report({.kind = EventKind::kRedo, .page = record.page, .lsn = record.lsn});
}

bool Pager::empty() {
  if (disk_.size(File::kData) == 0 && !cached(kMeta)) {
    return true;
  }
  return read(kMeta).type() != PageType::kMeta;
}

void Pager::format() {
  Page meta;
  meta.set_type(PageType::kMeta);
  store(meta.bytes.data() + kMagicAt, kMagic);
  store(meta.bytes.data() + kPageCountAt, PageId{1});
  fresh(kMeta);
  apply(kMeta, meta);
}

void Pager::begin() {
  if (in_transaction_) {
    throw std::logic_error("a transaction is already running");
  }
  in_transaction_ = true;
  last_ = 0;
}

void Pager::commit() {
  if (last_ != 0) {
    append({.type = RecordType::kCommit});
    if (log_.flush()) {
      report({.kind = EventKind::kSyncLog});
    }
    ++next_txn_;
  }
  in_transaction_ = false;
  last_ = 0;
  if (log_.size() >= options_.checkpoint_bytes) {
    checkpoint();
  }
}

void Pager::rollback() {
  if (last_ != 0) {
    rollback_to(0);
    append({.type = RecordType::kRollback});
    ++next_txn_;
  }
  in_transaction_ = false;
  last_ = 0;
}

std::size_t Pager::rollback_to(Lsn savepoint) {
  std::size_t undone = 0;
  Lsn lsn = last_;
  while (lsn != savepoint && lsn != 0) {
    const Record record = log_.read(lsn);
    if (record.type == RecordType::kChange) {
      Record undo{.type = RecordType::kUndo, .undo_next = record.undo_next, .page = record.page};
      for (const Range& range : record.ranges) {
        undo.ranges.push_back({.offset = range.offset, .before = {}, .after = range.before});
      }
      Frame& frame = fetch(record.page);
      write_ranges(frame.page, undo.ranges);
      frame.dirty = true;
      frame.lsn = append(std::move(undo));
      ++undone;
      report({.kind = EventKind::kUndo, .page = record.page, .lsn = lsn});
    }
    lsn = record.undo_next;
  }
  return undone;
}

Page Pager::read(PageId id) {
  if (quiet_) {
    const auto found = frames_.find(id);
    return found != frames_.end() ? found->second.page : load_page(id);
  }
  return fetch(id).page;
}

bool Pager::intact(const Page& page) {
  return load<std::uint32_t>(page.bytes.data()) == checksum(page);
}

void Pager::apply(PageId id, const Page& after) {
  if (!in_transaction_) {
    throw std::logic_error("pages can only change in a transaction");
  }
  const Page before = fetch(id).page;
  Record record{.type = RecordType::kChange, .page = id};
  record.ranges = difference(before, after);
  if (record.ranges.empty()) {
    return;
  }
  if (last_ == 0) {
    append({.type = RecordType::kBegin});
  }
  if (imaged_.insert(id).second) {
    if (before == Page{}) {
      record.base = Base::kZeros;
    } else {
      record.base = Base::kImage;
      record.image.assign(before.bytes.begin(), before.bytes.end());
    }
  }
  record.undo_next = last_;
  Frame& frame = fetch(id);
  frame.page = after;
  frame.dirty = true;
  frame.lsn = append(std::move(record));
}

Lsn Pager::append(Record record) {
  record.txn = next_txn_;
  const PageId page = record.page;
  last_ = log_.append(std::move(record));
  report({.kind = EventKind::kLogRecord, .page = page, .lsn = last_});
  return last_;
}

PageId Pager::allocate(const Page& content) {
  Page meta = read(kMeta);
  PageId id = meta.link();
  if (id != 0) {
    meta.set_link(read(id).link());
    apply(kMeta, meta);
  } else {
    id = load<PageId>(meta.bytes.data() + kPageCountAt);
    store(meta.bytes.data() + kPageCountAt, id + 1);
    apply(kMeta, meta);
    fresh(id);  // whatever the disk has there was never part of the database
  }
  apply(id, content);
  return id;
}

void Pager::release(PageId id) {
  Page meta = read(kMeta);
  Page free = read(id);
  free.set_type(PageType::kFree);
  free.set_link(meta.link());
  apply(id, free);
  meta.set_link(id);
  apply(kMeta, meta);
}

PageId Pager::page_count() { return load<PageId>(read(kMeta).bytes.data() + kPageCountAt); }

void Pager::checkpoint() {
  if (in_transaction_) {
    throw std::logic_error("no checkpoint during a transaction");
  }
  if (log_.size() == 0) {
    return;
  }
  for (auto& [id, frame] : frames_) {
    if (frame.dirty) {
      write_back(id, frame);
    }
  }
  disk_.sync(File::kData);
  report({.kind = EventKind::kSyncData});
  log_.restart(next_txn_);
  imaged_.clear();
  report({.kind = EventKind::kCheckpoint});
}

Page Pager::load_page(PageId id) const {
  Page page;
  disk_.read(File::kData, std::uint64_t{id} * kPageSize, page.bytes);
  if (!intact(page)) {
    throw Corrupt("page " + std::to_string(id) + " is damaged");
  }
  store(page.bytes.data(), std::uint32_t{0});
  return page;
}

Pager::Frame& Pager::fetch(PageId id) {
  if (const auto found = frames_.find(id); found != frames_.end()) {
    found->second.used = ++clock_;
    return found->second;
  }
  Frame frame;
  frame.page = load_page(id);
  report({.kind = EventKind::kReadPage, .page = id});
  make_room();
  frame.used = ++clock_;
  return frames_.emplace(id, frame).first->second;
}

// The page as zeros, without looking at the disk.
Pager::Frame& Pager::fresh(PageId id) {
  if (!cached(id)) {
    make_room();
  }
  Frame& frame = frames_[id];
  frame.page = Page{};
  frame.used = ++clock_;
  return frame;
}

void Pager::make_room() {
  while (frames_.size() >= options_.cache_pages) {
    const auto oldest =
        std::ranges::min_element(frames_, {}, [](const auto& entry) { return entry.second.used; });
    if (oldest->second.dirty) {
      write_back(oldest->first, oldest->second);
    }
    frames_.erase(oldest);
  }
}

void Pager::write_back(PageId id, Frame& frame) {
  if (log_.flush(frame.lsn)) {
    report({.kind = EventKind::kSyncLog});
  }
  Page page = frame.page;
  store(page.bytes.data(), checksum(page));
  disk_.write(File::kData, std::uint64_t{id} * kPageSize, page.bytes);
  frame.dirty = false;
  report({.kind = EventKind::kWritePage, .page = id});
}

}  // namespace crashdb
