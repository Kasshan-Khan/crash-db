// A prompt for trying the database. Everything lives in memory and is gone when it ends.

#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <iostream>
#include <memory>
#include <random>

#include "database.h"

using namespace crashdb;

namespace {

constexpr const char* kHelp = R"(Statements end with a semicolon:
  CREATE TABLE t (id INT PRIMARY KEY, name TEXT);   DROP TABLE t;
  INSERT, SELECT, UPDATE, DELETE, BEGIN, COMMIT, ROLLBACK, CHECKPOINT
Commands:
  .crash          cut the power now, then recover
  .crash 3        cut the power at the third disk operation from now
  .tree NAME      show the B+ tree of a table
  .trace          show or hide what happens on the disk and in the log
  .check          check that all pages are in order
  .quit
)";

std::string text_of(const Value& value) {
  if (const auto* number = std::get_if<std::int64_t>(&value)) {
    return std::to_string(*number);
  }
  const auto* text = std::get_if<std::string>(&value);
  return text != nullptr ? *text : "NULL";
}

void print_row(const std::vector<std::string>& cells, const std::vector<std::size_t>& widths) {
  for (std::size_t i = 0; i < cells.size(); ++i) {
    std::cout << (i == 0 ? " " : " | ") << cells[i]
              << std::string(widths[i] - cells[i].size(), ' ');
  }
  std::cout << '\n';
}

void print(const QueryResult& result) {
  if (!result.columns.empty()) {
    std::vector<std::vector<std::string>> lines{result.columns};
    for (const Row& row : result.rows) {
      std::vector<std::string>& line = lines.emplace_back();
      std::ranges::transform(row, std::back_inserter(line), text_of);
    }
    std::vector<std::size_t> widths(result.columns.size());
    for (const auto& line : lines) {
      for (std::size_t i = 0; i < line.size(); ++i) {
        widths[i] = std::max(widths[i], line[i].size());
      }
    }
    print_row(lines[0], widths);
    for (std::size_t i = 0; i < widths.size(); ++i) {
      std::cout << (i == 0 ? "-" : "-+-") << std::string(widths[i], '-');
    }
    std::cout << "-\n";
    for (std::size_t i = 1; i < lines.size(); ++i) {
      print_row(lines[i], widths);
    }
  }
  std::cout << result.message << '\n';
}

void print(const Event& event) {
  const std::string page = "page " + std::to_string(event.page);
  const std::string other = "page " + std::to_string(event.other);
  std::cout << "    ";
  switch (event.kind) {
    case EventKind::kReadPage: std::cout << "disk  read " << page; break;
    case EventKind::kWritePage: std::cout << "disk  write " << page; break;
    case EventKind::kSyncData: std::cout << "disk  sync the pages"; break;
    case EventKind::kSyncLog: std::cout << "log   write and sync"; break;
    case EventKind::kLogRecord: std::cout << "log   record " << event.lsn; break;
    case EventKind::kCheckpoint: std::cout << "log   start over (checkpoint)"; break;
    case EventKind::kSplit: std::cout << "tree  split " << page << ", new " << other; break;
    case EventKind::kMerge: std::cout << "tree  merge " << other << " into " << page; break;
    case EventKind::kBalance: std::cout << "tree  balance " << page << " and " << other; break;
    case EventKind::kRedo: std::cout << "redo  record " << event.lsn << " on " << page; break;
    case EventKind::kUndo: std::cout << "undo  record " << event.lsn << " on " << page; break;
  }
  std::cout << '\n';
}

class Shell {
 public:
  Shell() { open(); }

  void run() {
    const bool interactive = isatty(STDIN_FILENO) != 0;
    std::string sql;
    std::string line;
    while (true) {
      if (interactive) {
        std::cout << (sql.empty() ? "crash-db> " : "     ...> ") << std::flush;
      }
      if (!std::getline(std::cin, line)) {
        return;
      }
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      if (sql.empty() && line.starts_with('.')) {
        if (line == ".quit") {
          return;
        }
        guarded([&] { command(line); });
        continue;
      }
      sql += line + '\n';
      if (line.find_last_not_of(" \t") != std::string::npos &&
          line[line.find_last_not_of(" \t")] == ';') {
        guarded([&] {
          for (const std::string& statement : split_statements(sql)) {
            print(db_->execute(statement));
          }
        });
        sql.clear();
      }
    }
  }

 private:
  template <class Action>
  void guarded(Action action) {
    try {
      action();
    } catch (const Error& e) {
      std::cout << "Error: " << e.what() << '\n';
    } catch (const PowerCut&) {
      std::cout << "The power went out.\n";
      restart();
    }
  }

  void open() {
    db_ = std::make_unique<Database>(disk_, Options{}, [this](const Event& event) {
      if (trace_) {
        print(event);
      }
    });
  }

  void restart() {
    db_.reset();
    disk_.restore_power(random_);
    open();
    const Recovery& recovery = db_->pager().recovery();
    std::cout << "Recovered. Log records found: " << recovery.records
              << ", changes redone: " << recovery.redone;
    if (recovery.unfinished != 0) {
      std::cout << ", undone: " << recovery.undone << ", because transaction "
                << recovery.unfinished << " had not committed";
    }
    std::cout << ".\n";
  }

  void command(const std::string& line) {
    const std::size_t space = line.find(' ');
    const std::string name = line.substr(0, space);
    const std::string argument = space == std::string::npos ? "" : line.substr(space + 1);
    if (name == ".crash" && argument.empty()) {
      disk_.cut_power();
      throw PowerCut();
    }
    if (name == ".crash") {
      std::uint64_t n = 0;
      const auto [end, error] =
          std::from_chars(argument.data(), argument.data() + argument.size(), n);
      if (error != std::errc() || end != argument.data() + argument.size() || n == 0) {
        throw Error(".crash takes a number of disk operations, 1 or more");
      }
      disk_.cut_power_after(n);
      std::cout << "The power goes out at disk operation " << n << " from now.\n";
    } else if (name == ".tree") {
      tree(argument);
    } else if (name == ".trace") {
      trace_ = !trace_;
      std::cout << (trace_ ? "Showing" : "Hiding") << " what happens inside.\n";
    } else if (name == ".check") {
      db_->check();
      std::cout << "All pages are in order.\n";
    } else {
      std::cout << kHelp;
    }
  }

  void tree(const std::string& name) {
    for (const Table& table : db_->tables()) {
      if (table.name != name) {
        continue;
      }
      for (const BTree::NodeView& node : db_->tree(table).nodes()) {
        std::cout << std::string(node.depth * 4, ' ') << "page " << node.page << ", "
                  << node.used * 100 / Node::kCapacity << "% full:";
        for (const std::int64_t key : node.keys) {
          std::cout << ' ' << key;
        }
        std::cout << '\n';
      }
      return;
    }
    throw Error("there is no table " + name);
  }

  Disk disk_;
  std::mt19937_64 random_{std::random_device{}()};
  bool trace_ = false;
  std::unique_ptr<Database> db_;
};

}  // namespace

int main() {
  if (isatty(STDIN_FILENO) != 0) {
    std::cout << "A database you can crash. Type .help for help.\n";
  }
  Shell().run();
}
