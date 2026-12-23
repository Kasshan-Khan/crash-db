// Cuts the power at every possible moment and compares what is left with what was promised:
// everything committed is there, nothing unfinished is, and all pages are in order.
//
// If the power goes during a COMMIT, or a statement that is its own transaction, nobody was told
// how it ended. Then the state before and the state after are both right, but nothing in between.

#include <cstdlib>
#include <map>
#include <memory>
#include <random>

#include "check.h"
#include "database.h"

using namespace crashdb;

namespace {

using TableRows = std::map<std::int64_t, Row>;
using State = std::map<std::string, TableRows>;

State observe(Database& db) {
  State state;
  for (const Table& table : db.tables()) {
    TableRows& rows = state[table.name];
    for (Row& row : db.execute("SELECT * FROM " + table.name).rows) {
      const auto key = std::get<std::int64_t>(row[0]);
      rows[key] = std::move(row);
    }
  }
  return state;
}

struct Totals {
  std::size_t crashes = 0;
  std::size_t during_recovery = 0;
  std::size_t undone = 0;
  std::size_t in_doubt_kept = 0;
  std::size_t in_doubt_lost = 0;
} totals;

// Keeping all or none of the last writes is likely in practice, but hardly ever happens by chance.
void restore_power(Disk& disk, std::mt19937_64& random) {
  static constexpr Survival kOdds[] = {Survival::kNone, Survival::kAll, Survival::kRandom,
                                       Survival::kRandom};
  disk.restore_power(random, kOdds[random() % 4]);
}

// Restores the power and opens the database, sometimes with more power cuts while it recovers.
std::unique_ptr<Database> reopen(Disk& disk, Options options, std::mt19937_64& random) {
  restore_power(disk, random);
  ++totals.crashes;
  while (true) {
    if (random() % 3 == 0) {
      disk.cut_power_after(1 + random() % 12);
    }
    try {
      auto db = std::make_unique<Database>(disk, options);
      disk.cut_power_after(0);
      totals.undone += db->pager().recovery().unfinished != 0 ? 1 : 0;
      return db;
    } catch (const PowerCut&) {
      ++totals.during_recovery;
      restore_power(disk, random);
    }
  }
}

// Checks the database after a crash and returns the state it is in.
State verify(std::unique_ptr<Database>& db, Disk& disk, Options options, std::mt19937_64& random,
             const State& before, const State& after) {
  db = reopen(disk, options, random);
  db->check();
  const State found = observe(*db);
  check::that(found == before || found == after, "the state is neither the old nor the new one");
  if (before != after) {
    ++(found == after ? totals.in_doubt_kept : totals.in_doubt_lost);
  }
  // Having been seen, it has to stay.
  disk.cut_power();
  db = reopen(disk, options, random);
  check::that(observe(*db) == found, "the state changed without a statement");
  return found;
}

// Moves money between accounts, then cuts the power at every write and sync of the whole run.
void every_moment_of_a_money_transfer() {
  const Options options{.cache_pages = 3, .checkpoint_bytes = 3000};
  const auto run = [&](Database& db) {
    db.execute("CREATE TABLE accounts (id INT PRIMARY KEY, balance INT, note TEXT)");
    for (int id = 0; id < 40; ++id) {
      db.execute("INSERT INTO accounts VALUES (" + std::to_string(id) + ", 100, 'new')");
    }
    for (int i = 0; i < 12; ++i) {
      db.execute("BEGIN");
      db.execute("UPDATE accounts SET balance = balance - 10, note = 'paid for a lot of things' "
                 "WHERE id = " + std::to_string(i * 3));
      db.execute("UPDATE accounts SET balance = balance + 10 WHERE id = " +
                 std::to_string(39 - i));
      db.execute(i % 4 == 3 ? "ROLLBACK" : "COMMIT");
    }
  };
  Disk whole;
  {
    Database db(whole, options);
    run(db);
  }
  for (std::uint64_t moment = 1; moment <= whole.operations(); ++moment) {
    for (unsigned seed = 0; seed < 8; ++seed) {
      check::context = "moment " + std::to_string(moment) + ", seed " + std::to_string(seed);
      std::mt19937_64 random(moment * 1000 + seed);
      Disk disk;
      disk.cut_power_after(moment);
      try {
        Database db(disk, options);
        run(db);
        check::that(false, "the power cut did not happen");
      } catch (const PowerCut&) {
      }
      const auto db = reopen(disk, options, random);
      db->check();
      const State state = observe(*db);
      if (state.empty()) {
        continue;
      }
      std::int64_t sum = 0;
      for (const auto& [id, row] : state.at("accounts")) {
        sum += std::get<std::int64_t>(row[1]);
      }
      check::equal(sum, static_cast<std::int64_t>(state.at("accounts").size()) * 100);
    }
  }
}

class Workload {
 public:
  explicit Workload(std::uint64_t seed) : random_(seed) {
    options_.cache_pages = 1 + random_() % 20;
    options_.checkpoint_bytes = 500 + random_() % 20000;
  }

  void run(int crashes) {
    db_ = std::make_unique<Database>(disk_, options_);
    for (int i = 0; i < crashes; ++i) {
      disk_.cut_power_after(1 + random_() % 150);
      try {
        while (true) {
          step();
        }
      } catch (const PowerCut&) {
      }
      committed_ = verify(db_, disk_, options_, random_, committed_, promised_);
      current_ = promised_ = committed_;
      open_ = false;
    }
  }

 private:
  // Runs one statement and keeps `current_`, the state that the statement should lead to.
  void step() {
    const std::string table = random_() % 5 == 0 ? "b" : "a";
    const bool exists = current_.contains(table);
    State next = current_;
    switch (const auto roll = random_() % 100; roll) {
      default:
        if (roll < 10) {
          return open_ ? finish(random_() % 3 != 0) : start();
        }
        if (!exists) {
          next[table] = {};
          return change("CREATE TABLE " + table + " (id INT PRIMARY KEY, n INT, text TEXT)", next);
        }
        if (roll < 11) {
          next.erase(table);
          return change("DROP TABLE " + table, next);
        }
        if (roll < 13) {
          return fail(table);
        }
        if (roll < 65) {
          return insert(table, next);
        }
        if (roll < 82) {
          return update(table, next);
        }
        return remove(table, next);
    }
  }

  void start() {
    db_->execute("BEGIN");
    open_ = true;
  }

  void finish(bool commit) {
    if (commit) {
      promised_ = current_;
      db_->execute("COMMIT");
      committed_ = current_;
    } else {
      db_->execute("ROLLBACK");
      current_ = committed_;
    }
    open_ = false;
  }

  void change(const std::string& sql, State next) {
    if (!open_) {
      promised_ = next;
    }
    db_->execute(sql);
    current_ = std::move(next);
    if (!open_) {
      committed_ = current_;
    }
  }

  // A statement that fails after it has changed something.
  void fail(const std::string& table) {
    const TableRows& rows = current_.at(table);
    if (rows.empty()) {
      return;
    }
    std::string sql = "INSERT INTO " + table + " VALUES ";
    for (int i = 0; i < 10; ++i) {
      sql += "(" + std::to_string(100000 + i) + ", 0, 'must not stay'), ";
    }
    sql += "(" + std::to_string(rows.begin()->first) + ", 0, 'exists')";
    try {
      db_->execute(sql);
      check::that(false, "the key exists, so this has to fail");
    } catch (const Error&) {
    }
  }

  void insert(const std::string& table, State& next) {
    std::string sql;
    for (std::uint64_t i = random_() % 6 + 1; i > 0; --i) {
      const auto key = static_cast<std::int64_t>(random_() % 500);
      const auto n = static_cast<std::int64_t>(random_() % 20);
      const std::string text(random_() % 90, static_cast<char>('a' + random_() % 26));
      if (next[table].emplace(key, Row{key, n, text}).second) {
        sql += (sql.empty() ? "INSERT INTO " + table + " VALUES (" : ", (") + std::to_string(key) +
               ", " + std::to_string(n) + ", '" + text + "')";
      }
    }
    if (!sql.empty()) {
      change(sql, next);
    }
  }

  void update(const std::string& table, State& next) {
    const auto n = static_cast<std::int64_t>(random_() % 20);
    const std::string text(random_() % 90, 'u');
    const bool long_change = random_() % 2 == 0;
    for (auto& [key, row] : next[table]) {
      if (std::get<std::int64_t>(row[1]) == n) {
        row[1] = n + 1;
        if (long_change) {
          row[2] = text;
        }
      }
    }
    change("UPDATE " + table + " SET n = n + 1" + (long_change ? ", text = '" + text + "'" : "") +
               " WHERE n = " + std::to_string(n), next);
  }

  void remove(const std::string& table, State& next) {
    const auto low = static_cast<std::int64_t>(random_() % 500);
    const auto high = low + static_cast<std::int64_t>(random_() % 60);
    std::erase_if(next[table], [&](const auto& e) { return e.first >= low && e.first < high; });
    change("DELETE FROM " + table + " WHERE id >= " + std::to_string(low) + " AND id < " +
               std::to_string(high), next);
  }

  std::mt19937_64 random_;
  Options options_;
  Disk disk_;
  std::unique_ptr<Database> db_;
  bool open_ = false;
  State committed_;  // what has to be there after a crash
  State promised_;   // what may be there instead, if the crash interrupts a commit
  State current_;    // as the open transaction sees it
};

void random_work() {
  const auto setting = [](const char* name, std::uint64_t otherwise) {
    const char* value = std::getenv(name);
    return value != nullptr ? std::strtoull(value, nullptr, 10) : otherwise;
  };
  const std::uint64_t first = setting("CRASH_SEED", 1);
  const std::uint64_t runs = setting("CRASH_RUNS", 300);
  for (std::uint64_t seed = first; seed < first + runs; ++seed) {
    check::context = "random work, seed " + std::to_string(seed);
    Workload(seed).run(10);
  }
}

}  // namespace

int main() {
  const int result = check::run({
      {"every moment of a money transfer", every_moment_of_a_money_transfer},
      {"random work", random_work},
  });
  std::printf("%zu power cuts and %zu more during recovery; %zu unfinished transactions undone; "
              "interrupted commits: %zu kept, %zu lost\n",
              totals.crashes, totals.during_recovery, totals.undone, totals.in_doubt_kept,
              totals.in_doubt_lost);
  return result;
}
