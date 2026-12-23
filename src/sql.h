#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace crashdb {

// Something is wrong with a statement. It has changed nothing.
struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

enum class Type : std::uint8_t { kInt, kText };

// monostate is NULL: the MIN, MAX or SUM of no rows. Columns cannot hold it.
using Value = std::variant<std::monostate, std::int64_t, std::string>;
using Row = std::vector<Value>;

struct Column {
  std::string name;
  Type type{};
};

struct Operand {
  std::string column;  // empty for a literal
  Value literal;
};

// A sum such as `balance - 10`.
struct Expr {
  Operand first;
  std::vector<std::pair<char, Operand>> rest;  // '+' or '-'
  std::string text;
};

enum class Compare : std::uint8_t { kEqual, kNotEqual, kLess, kLessEqual, kGreater, kGreaterEqual };

struct Condition {
  Expr left;
  Compare op{};
  Expr right;
};

enum class Aggregate : std::uint8_t { kNone, kCount, kSum, kMin, kMax };

struct SelectItem {
  Aggregate aggregate = Aggregate::kNone;
  Expr expr;  // unused for COUNT(*)
  std::string name;
};

struct CreateTable {
  std::string name;
  std::vector<Column> columns;
  std::size_t key = 0;
};
struct DropTable {
  std::string name;
};
struct Insert {
  std::string table;
  std::vector<std::string> columns;  // empty: all of them, in order
  std::vector<std::vector<Expr>> rows;
};
struct Select {
  std::vector<SelectItem> items;  // empty for *
  std::string table;
  std::vector<Condition> where;
  std::string order_by;
  bool descending = false;
  std::optional<std::int64_t> limit;
};
struct Update {
  std::string table;
  std::vector<std::pair<std::string, Expr>> set;
  std::vector<Condition> where;
};
struct Delete {
  std::string table;
  std::vector<Condition> where;
};
struct Begin {};
struct Commit {};
struct Rollback {};
struct Checkpoint {};

using Statement = std::variant<CreateTable, DropTable, Insert, Select, Update, Delete, Begin, Commit,
                               Rollback, Checkpoint>;

Statement parse(std::string_view sql);
// Cuts a script at its semicolons, but not at those in strings and comments.
std::vector<std::string> split_statements(std::string_view script);

}  // namespace crashdb
