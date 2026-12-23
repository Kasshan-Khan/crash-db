#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "btree.h"
#include "pager.h"
#include "sql.h"

namespace crashdb {

struct Table {
  std::int64_t id = 0;
  std::string name;
  PageId root = 0;
  std::vector<Column> columns;
  std::size_t key = 0;  // index of the primary key column
};

struct QueryResult {
  std::vector<std::string> columns;  // empty for statements without rows
  std::vector<Row> rows;
  std::string message;  // what happened, or how the rows were found
};

// Runs SQL on a disk. Each table is a B+ tree of rows sorted by primary key, and the list of
// tables is one more tree.
class Database {
 public:
  // Repairs the database first if the power went out.
  explicit Database(Disk& disk, Options options = {}, Listener listener = {});

  // Runs one statement. Throws Error if it is wrong, and then it has changed nothing.
  // After PowerCut the object is useless: restore the power and make a new one.
  QueryResult execute(std::string_view sql);

  std::vector<Table> tables();
  BTree tree(const Table& table) { return {pager_, table.root}; }
  // Throws Corrupt unless every tree is in order and every page is used exactly once.
  void check();

  Pager& pager() { return pager_; }

 private:
  QueryResult run(const CreateTable& statement);
  QueryResult run(const DropTable& statement);
  QueryResult run(const Insert& statement);
  QueryResult run(const Select& statement);
  QueryResult run(const Update& statement);
  QueryResult run(const Delete& statement);

  Table find_table(const std::string& name);
  // Calls visit(row) for the rows that match, until it returns false. Returns how it searched.
  template <class Visit>
  std::string search(const Table& table, const std::vector<Condition>& where, Visit visit);

  Disk& disk_;
  Pager pager_;
  BTree catalog_;
};

}  // namespace crashdb
