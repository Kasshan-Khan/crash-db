#include <map>
#include <random>

#include "btree.h"
#include "check.h"

using namespace crashdb;

namespace {

Buffer bytes(std::size_t size, std::uint8_t value) { return Buffer(size, value); }

Buffer read(const Disk& disk, std::uint64_t offset, std::size_t size) {
  Buffer out(size);
  disk.read(File::kData, offset, out);
  return out;
}

void disk_keeps_only_what_was_synced() {
  bool lost = false;
  bool kept = false;
  bool torn = false;
  for (unsigned seed = 0; seed < 200; ++seed) {
    std::mt19937_64 random(seed);
    Disk disk;
    disk.write(File::kData, 0, bytes(256, 1));
    disk.sync(File::kData);
    disk.write(File::kData, 0, bytes(128, 2));
    disk.cut_power();
    try {
      read(disk, 0, 1);
      check::that(false, "a disk without power must not answer");
    } catch (const PowerCut&) {
    }
    disk.restore_power(random);
    check::equal(read(disk, 128, 128), bytes(128, 1));
    const Buffer first = read(disk, 0, 64);
    const Buffer second = read(disk, 64, 64);
    check::that(first == bytes(64, 1) || first == bytes(64, 2), "a sector is never torn");
    check::that(second == bytes(64, 1) || second == bytes(64, 2), "a sector is never torn");
    lost |= first == bytes(64, 1) && second == bytes(64, 1);
    kept |= first == bytes(64, 2) && second == bytes(64, 2);
    torn |= first != second;
  }
  check::that(lost && kept && torn, "every outcome has to come up");
}

// Three records are written, and the power cut loses only the one in the middle. After reopening,
// a new record takes its place exactly. The third one must not come back.
void log_does_not_revive_records_behind_a_gap() {
  const Record a{.type = RecordType::kBegin, .txn = 1};
  const Record b{.type = RecordType::kBegin, .txn = 2};
  const Record c{.type = RecordType::kBegin, .txn = 3};
  Disk disk;
  Log log(disk);
  log.open();
  log.append(a);
  const Lsn at = log.append(b);
  const Lsn end = log.append(c);
  log.flush();
  disk.write(File::kLog, kSectorSize + at - 1, Buffer(end - at));

  Log reopened(disk);
  check::equal(reopened.open().size(), 1u);
  reopened.append({.type = RecordType::kBegin, .txn = 4});
  reopened.flush();

  Log again(disk);
  const std::vector<Record> records = again.open();
  check::equal(records.size(), 2u);
  check::equal(records[1].txn, 4u);
}

void log_forgets_records_from_before_a_checkpoint() {
  Disk disk;
  Log log(disk);
  log.open();
  for (TxnId txn = 1; txn <= 5; ++txn) {
    log.append({.type = RecordType::kBegin, .txn = txn});
  }
  log.flush();
  log.restart(6);
  log.append({.type = RecordType::kBegin, .txn = 6});
  log.flush();

  Log reopened(disk);
  const std::vector<Record> records = reopened.open();
  check::equal(records.size(), 1u);
  check::equal(records[0].txn, 6u);
  check::equal(reopened.first_txn(), 6u);
}

// Random inserts, updates and deletes, compared with std::map. Growing and shrinking phases take
// the tree through splits and merges at every level.
void tree_matches_a_map() {
  for (unsigned seed = 0; seed < 30; ++seed) {
    check::context = "seed " + std::to_string(seed);
    std::mt19937_64 random(seed);
    Disk disk;
    Pager pager(disk, {.cache_pages = 1 + random() % 12, .checkpoint_bytes = 4096});
    pager.begin();
    pager.format();
    BTree tree(pager, BTree::create(pager));
    std::map<std::int64_t, Buffer> model;
    const std::int64_t keys = seed % 3 == 0 ? 60 : 4000;
    std::size_t deepest = 0;
    for (int step = 0; step < 6000; ++step) {
      const bool growing = step % 3000 < 1700;
      const auto key = static_cast<std::int64_t>(random() % static_cast<std::uint64_t>(keys)) - 30;
      const Buffer value(random() % (Node::kMaxValue + 1), static_cast<std::uint8_t>(random()));
      if (random() % 10 < (growing ? 8u : 2u)) {
        const bool added = tree.insert(key, value);
        check::equal(added, model.emplace(key, value).second);
        if (!added) {
          tree.update(key, value);
          model[key] = value;
        }
      } else {
        const auto next = model.lower_bound(key);
        const std::int64_t victim = next == model.end() ? key : next->first;
        check::equal(tree.erase(victim), model.erase(victim) == 1);
      }
      if (step % 100 == 0) {
        std::set<PageId> pages;
        tree.check(pages);
        deepest = std::max(deepest, tree.nodes().back().depth);
        auto expected = model.lower_bound(key);
        tree.scan(key, key + 500, [&](std::int64_t k, ByteView v) {
          check::that(expected != model.end() && expected->first == k &&
                          std::ranges::equal(expected->second, v),
                      "the scan differs from the map");
          ++expected;
          return true;
        });
        check::that(expected == model.end() || expected->first > key + 500, "the scan ends early");
        pager.commit();
        pager.begin();
      }
    }
    check::that(keys == 60 || deepest >= 2, "the tree should have three levels");
    while (!model.empty()) {
      check::that(tree.erase(model.begin()->first), "the key has to be there");
      model.erase(model.begin());
    }
    check::equal(tree.nodes().size(), 1u);
  }
}

void rollback_restores_every_page() {
  Disk disk;
  Pager pager(disk, {.cache_pages = 4});
  pager.begin();
  pager.format();
  BTree tree(pager, BTree::create(pager));
  for (std::int64_t key = 0; key < 200; ++key) {
    tree.insert(key * 2, bytes(40, 7));
  }
  pager.commit();
  std::vector<Page> before;
  for (PageId id = 0; id < pager.page_count(); ++id) {
    before.push_back(pager.read(id));
  }

  pager.begin();
  for (std::int64_t key = 0; key < 150; ++key) {
    tree.erase(key * 2);
    tree.insert(key * 2 + 1000, bytes(90, 9));
  }
  const Lsn half = pager.savepoint();
  std::vector<Page> middle;
  for (PageId id = 0; id < pager.page_count(); ++id) {
    middle.push_back(pager.read(id));
  }
  for (std::int64_t key = 150; key < 200; ++key) {
    tree.erase(key * 2);
  }
  pager.rollback_to(half);
  for (PageId id = 0; id < middle.size(); ++id) {
    check::that(pager.read(id) == middle[id], "page differs after a partial rollback");
  }
  pager.rollback();
  check::equal(pager.page_count(), static_cast<PageId>(before.size()));
  for (PageId id = 0; id < before.size(); ++id) {
    check::that(pager.read(id) == before[id], "page differs after a rollback");
  }
}

}  // namespace

int main() {
  return check::run({
      {"the disk keeps only what was synced", disk_keeps_only_what_was_synced},
      {"the log does not revive records behind a gap", log_does_not_revive_records_behind_a_gap},
      {"the log forgets records from before a checkpoint",
       log_forgets_records_from_before_a_checkpoint},
      {"the tree matches a map", tree_matches_a_map},
      {"rollback restores every page", rollback_restores_every_page},
  });
}
