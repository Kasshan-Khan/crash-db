#include "database.h"

#include <algorithm>
#include <compare>

namespace crashdb {
namespace {

constexpr PageId kCatalogRoot = 1;  // the first page allocated in a new database

void append_text(Buffer& out, const std::string& text) {
  append(out, static_cast<std::uint8_t>(text.size()));
  append(out, ByteView(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

std::string read_text(Reader& in) {
  const ByteView bytes = in.next(in.next<std::uint8_t>());
  return {bytes.begin(), bytes.end()};
}

void require_fit(std::size_t size, const char* what) {
  if (size > Node::kMaxValue) {
    throw Error(std::string(what) + " is too long: it takes " + std::to_string(size) +
                " bytes, and " + std::to_string(Node::kMaxValue) + " are possible");
  }
}

// Texts store their length in one byte, so they are checked before the whole row is.
void require_short(const std::string& text) {
  if (text.size() > Node::kMaxValue) {
    require_fit(text.size(), "the text");
  }
}

Buffer encode_table(const Table& table) {
  Buffer out;
  append(out, table.root);
  append(out, static_cast<std::uint8_t>(table.key));
  append_text(out, table.name);
  for (const Column& column : table.columns) {
    append(out, column.type);
    append_text(out, column.name);
  }
  return out;
}

Table decode_table(std::int64_t id, ByteView bytes) {
  Reader in(bytes);
  Table table{.id = id};
  table.root = in.next<PageId>();
  table.key = in.next<std::uint8_t>();
  table.name = read_text(in);
  while (!in.done()) {
    const Type type = in.next<Type>();
    table.columns.push_back({.name = read_text(in), .type = type});
  }
  return table;
}

// The key is not part of it, since the tree stores it anyway.
Buffer encode_row(const Table& table, const Row& row) {
  Buffer out;
  for (std::size_t i = 0; i < row.size(); ++i) {
    if (i == table.key) {
      continue;
    }
    if (const auto* text = std::get_if<std::string>(&row[i])) {
      require_short(*text);
      append_text(out, *text);
    } else {
      append(out, std::get<std::int64_t>(row[i]));
    }
  }
  require_fit(out.size(), "the row");
  return out;
}

Row decode_row(const Table& table, std::int64_t key, ByteView bytes) {
  Reader in(bytes);
  Row row;
  for (std::size_t i = 0; i < table.columns.size(); ++i) {
    if (i == table.key) {
      row.emplace_back(key);
    } else if (table.columns[i].type == Type::kInt) {
      row.emplace_back(in.next<std::int64_t>());
    } else {
      row.emplace_back(read_text(in));
    }
  }
  return row;
}

std::size_t column_index(const Table& table, const std::string& name) {
  const auto found = std::ranges::find(table.columns, name, &Column::name);
  if (found == table.columns.end()) {
    throw Error("there is no column " + name + " in table " + table.name);
  }
  return static_cast<std::size_t>(found - table.columns.begin());
}

const char* name_of(Type type) { return type == Type::kInt ? "INT" : "TEXT"; }

Type type_of(const Table& table, const Operand& operand) {
  if (!operand.column.empty()) {
    return table.columns[column_index(table, operand.column)].type;
  }
  return std::holds_alternative<std::string>(operand.literal) ? Type::kText : Type::kInt;
}

Type type_of(const Table& table, const Expr& expr) {
  const Type type = type_of(table, expr.first);
  for (const auto& [sign, operand] : expr.rest) {
    if (type != Type::kInt || type_of(table, operand) != Type::kInt) {
      throw Error("cannot calculate with text in " + expr.text);
    }
  }
  return type;
}

void require_type(const Table& table, const Expr& expr, const Column& column) {
  if (type_of(table, expr) != column.type) {
    throw Error("column " + column.name + " is " + name_of(column.type) + ", but " + expr.text +
                " is not");
  }
}

std::int64_t add(std::int64_t a, std::int64_t b, bool subtract) {
  std::int64_t result = 0;
  if (subtract ? __builtin_sub_overflow(a, b, &result) : __builtin_add_overflow(a, b, &result)) {
    throw Error("the result is too large for an INT");
  }
  return result;
}

Value evaluate(const Table& table, const Operand& operand, const Row& row) {
  return operand.column.empty() ? operand.literal : row[column_index(table, operand.column)];
}

Value evaluate(const Table& table, const Expr& expr, const Row& row) {
  Value value = evaluate(table, expr.first, row);
  for (const auto& [sign, operand] : expr.rest) {
    value = add(std::get<std::int64_t>(value),
                std::get<std::int64_t>(evaluate(table, operand, row)), sign == '-');
  }
  return value;
}

bool holds(Compare op, std::strong_ordering order) {
  switch (op) {
    case Compare::kEqual: return order == 0;
    case Compare::kNotEqual: return order != 0;
    case Compare::kLess: return order < 0;
    case Compare::kLessEqual: return order <= 0;
    case Compare::kGreater: return order > 0;
    case Compare::kGreaterEqual: return order >= 0;
  }
  return false;
}

bool is_constant(const Expr& expr) {
  return expr.first.column.empty() &&
         std::ranges::all_of(expr.rest, [](const auto& term) { return term.second.column.empty(); });
}

Compare flipped(Compare op) {
  switch (op) {
    case Compare::kLess: return Compare::kGreater;
    case Compare::kLessEqual: return Compare::kGreaterEqual;
    case Compare::kGreater: return Compare::kLess;
    case Compare::kGreaterEqual: return Compare::kLessEqual;
    default: return op;
  }
}

struct KeyRange {
  std::int64_t low = BTree::kSmallest;
  std::int64_t high = BTree::kLargest;
  bool empty = false;
};

// The keys that the conditions leave possible.
KeyRange key_range(const Table& table, const std::vector<Condition>& where) {
  const std::string& key = table.columns[table.key].name;
  const auto is_key = [&](const Expr& e) { return e.first.column == key && e.rest.empty(); };
  KeyRange range;
  for (const Condition& condition : where) {
    const bool left = is_key(condition.left) && is_constant(condition.right);
    if (!left && !(is_key(condition.right) && is_constant(condition.left))) {
      continue;
    }
    const auto bound = std::get<std::int64_t>(
        evaluate(table, left ? condition.right : condition.left, {}));
    const Compare op = left ? condition.op : flipped(condition.op);
    if (op == Compare::kEqual || op == Compare::kGreaterEqual) {
      range.low = std::max(range.low, bound);
    }
    if (op == Compare::kEqual || op == Compare::kLessEqual) {
      range.high = std::min(range.high, bound);
    }
    if (op == Compare::kGreater) {
      bound == BTree::kLargest ? range.empty = true : range.low = std::max(range.low, bound + 1);
    }
    if (op == Compare::kLess) {
      bound == BTree::kSmallest ? range.empty = true : range.high = std::min(range.high, bound - 1);
    }
  }
  range.empty = range.empty || range.low > range.high;
  return range;
}

std::string plural(std::size_t count, const std::string& what) {
  return std::to_string(count) + " " + what + (count == 1 ? "" : "s");
}

Row aggregate(const Table& table, const std::vector<SelectItem>& items,
              const std::vector<Row>& rows) {
  Row result;
  for (const SelectItem& item : items) {
    if (item.aggregate == Aggregate::kCount) {
      result.emplace_back(static_cast<std::int64_t>(rows.size()));
      continue;
    }
    Value total;
    for (const Row& row : rows) {
      Value value = evaluate(table, item.expr, row);
      if (std::holds_alternative<std::monostate>(total)) {
        total = std::move(value);
      } else if (item.aggregate == Aggregate::kSum) {
        total = add(std::get<std::int64_t>(total), std::get<std::int64_t>(value), false);
      } else if (item.aggregate == Aggregate::kMin ? value < total : value > total) {
        total = std::move(value);
      }
    }
    result.push_back(std::move(total));
  }
  return result;
}

}  // namespace

Database::Database(Disk& disk, Options options, Listener listener)
    : disk_(disk), pager_(disk, options, std::move(listener)), catalog_(pager_, kCatalogRoot) {
  if (pager_.empty()) {
    pager_.begin();
    pager_.format();
    BTree::create(pager_);
    pager_.commit();
  }
}

QueryResult Database::execute(std::string_view sql) {
  if (!disk_.has_power()) {
    throw PowerCut();
  }
  const Statement statement = parse(sql);
  if (std::holds_alternative<Begin>(statement)) {
    if (pager_.in_transaction()) {
      throw Error("a transaction is already open");
    }
    pager_.begin();
    return {.columns = {}, .rows = {}, .message = "Transaction started"};
  }
  if (std::holds_alternative<Commit>(statement) || std::holds_alternative<Rollback>(statement)) {
    if (!pager_.in_transaction()) {
      throw Error("no transaction is open");
    }
    const bool commit = std::holds_alternative<Commit>(statement);
    commit ? pager_.commit() : pager_.rollback();
    return {.columns = {}, .rows = {}, .message = commit ? "Committed" : "Rolled back"};
  }
  if (std::holds_alternative<Checkpoint>(statement)) {
    if (pager_.in_transaction()) {
      throw Error("CHECKPOINT is not possible in a transaction");
    }
    pager_.checkpoint();
    return {.columns = {}, .rows = {}, .message = "All pages are on the disk"};
  }

  // A statement on its own is a transaction. In a transaction, a failed one only undoes itself.
  const bool alone = !pager_.in_transaction();
  if (alone) {
    pager_.begin();
  }
  const Lsn start = pager_.savepoint();
  QueryResult result;
  try {
    result = std::visit(
        [&](const auto& s) -> QueryResult {
          if constexpr (requires { run(s); }) {
            return run(s);
          } else {
            throw std::logic_error("handled above");
          }
        },
        statement);
  } catch (const Error&) {
    if (alone) {
      pager_.rollback();
    } else {
      pager_.rollback_to(start);
    }
    throw;
  }
  if (alone) {
    pager_.commit();
  }
  return result;
}

std::vector<Table> Database::tables() {
  std::vector<Table> tables;
  catalog_.scan(BTree::kSmallest, BTree::kLargest, [&](std::int64_t id, ByteView value) {
    tables.push_back(decode_table(id, value));
    return true;
  });
  return tables;
}

Table Database::find_table(const std::string& name) {
  for (Table& table : tables()) {
    if (table.name == name) {
      return std::move(table);
    }
  }
  throw Error("there is no table " + name);
}

QueryResult Database::run(const CreateTable& statement) {
  Table table{.id = 1, .name = statement.name, .columns = statement.columns, .key = statement.key};
  for (const Table& other : tables()) {
    if (other.name == table.name) {
      throw Error("table " + table.name + " exists already");
    }
    table.id = other.id + 1;
  }
  require_short(table.name);
  for (const Column& column : table.columns) {
    require_short(column.name);
  }
  require_fit(encode_table(table).size(), "the table definition");
  table.root = BTree::create(pager_);
  catalog_.insert(table.id, encode_table(table));
  return {.columns = {}, .rows = {}, .message = "Created table " + table.name};
}

QueryResult Database::run(const DropTable& statement) {
  const Table table = find_table(statement.name);
  tree(table).destroy();
  catalog_.erase(table.id);
  return {.columns = {}, .rows = {}, .message = "Dropped table " + table.name};
}

QueryResult Database::run(const Insert& statement) {
  const Table table = find_table(statement.table);
  std::vector<std::size_t> places;  // of the given values in the row
  if (statement.columns.empty()) {
    for (std::size_t i = 0; i < table.columns.size(); ++i) {
      places.push_back(i);
    }
  }
  for (const std::string& name : statement.columns) {
    const std::size_t place = column_index(table, name);
    if (std::ranges::find(places, place) != places.end()) {
      throw Error("column " + name + " appears twice");
    }
    places.push_back(place);
  }
  for (std::size_t i = 0; i < table.columns.size(); ++i) {
    if (std::ranges::find(places, i) == places.end()) {
      throw Error("column " + table.columns[i].name + " needs a value");
    }
  }

  BTree rows = tree(table);
  for (const std::vector<Expr>& values : statement.rows) {
    if (values.size() != places.size()) {
      throw Error("expected " + plural(places.size(), "value") + ", but found " +
                  std::to_string(values.size()));
    }
    Row row(table.columns.size());
    for (std::size_t i = 0; i < values.size(); ++i) {
      if (!is_constant(values[i])) {
        throw Error("VALUES cannot use columns");
      }
      require_type(table, values[i], table.columns[places[i]]);
      row[places[i]] = evaluate(table, values[i], {});
    }
    const auto key = std::get<std::int64_t>(row[table.key]);
    if (!rows.insert(key, encode_row(table, row))) {
      throw Error("table " + table.name + " already has a row with " +
                  table.columns[table.key].name + " = " + std::to_string(key));
    }
  }
  return {.columns = {},
          .rows = {},
          .message = "Inserted " + plural(statement.rows.size(), "row")};
}

template <class Visit>
std::string Database::search(const Table& table, const std::vector<Condition>& where,
                             Visit visit) {
  for (const Condition& condition : where) {
    if (type_of(table, condition.left) != type_of(table, condition.right)) {
      throw Error("cannot compare " + condition.left.text + " with " + condition.right.text +
                  ": one is a number and one is text");
    }
  }
  const KeyRange range = key_range(table, where);
  if (range.empty) {
    return "no key can match";
  }
  tree(table).scan(range.low, range.high, [&](std::int64_t key, ByteView bytes) {
    const Row row = decode_row(table, key, bytes);
    const bool matches = std::ranges::all_of(where, [&](const Condition& condition) {
      return holds(condition.op, evaluate(table, condition.left, row) <=>
                                     evaluate(table, condition.right, row));
    });
    return !matches || visit(row);
  });
  if (range.low == range.high) {
    return "looked up one key";
  }
  return range.low == BTree::kSmallest && range.high == BTree::kLargest ? "read the whole table"
                                                                        : "read a range of keys";
}

QueryResult Database::run(const Select& statement) {
  const Table table = find_table(statement.table);
  QueryResult result;
  const auto is_aggregate = [](const SelectItem& i) { return i.aggregate != Aggregate::kNone; };
  const bool aggregates = std::ranges::any_of(statement.items, is_aggregate);
  if (aggregates && !std::ranges::all_of(statement.items, is_aggregate)) {
    throw Error("columns and aggregates cannot be mixed, because there is no GROUP BY");
  }
  if (aggregates && !statement.order_by.empty()) {
    throw Error("ORDER BY makes no sense for a single row");
  }
  for (const SelectItem& item : statement.items) {
    if (item.aggregate != Aggregate::kCount && type_of(table, item.expr) == Type::kText &&
        item.aggregate == Aggregate::kSum) {
      throw Error("cannot add up text in " + item.name);
    }
    result.columns.push_back(item.name);
  }
  if (statement.items.empty()) {
    for (const Column& column : table.columns) {
      result.columns.push_back(column.name);
    }
  }

  const std::size_t sort_by =
      statement.order_by.empty() ? table.key : column_index(table, statement.order_by);
  const bool sort = sort_by != table.key || statement.descending;
  const auto limit = static_cast<std::uint64_t>(statement.limit.value_or(BTree::kLargest));
  const bool stop_early = !sort && !aggregates;

  std::vector<Row> rows;
  result.message = search(table, statement.where, [&](const Row& row) {
    if (stop_early && rows.size() >= limit) {
      return false;
    }
    rows.push_back(row);
    return true;
  });
  if (aggregates) {
    rows = {aggregate(table, statement.items, rows)};
  }
  if (sort) {
    std::ranges::stable_sort(rows, [&](const Row& a, const Row& b) {
      return statement.descending ? b[sort_by] < a[sort_by] : a[sort_by] < b[sort_by];
    });
  }
  if (rows.size() > limit) {
    rows.resize(static_cast<std::size_t>(limit));
  }
  if (!aggregates && !statement.items.empty()) {
    for (Row& row : rows) {
      Row selected;
      for (const SelectItem& item : statement.items) {
        selected.push_back(evaluate(table, item.expr, row));
      }
      row = std::move(selected);
    }
  }
  result.message = plural(rows.size(), "row") + ", " + result.message;
  result.rows = std::move(rows);
  return result;
}

QueryResult Database::run(const Update& statement) {
  const Table table = find_table(statement.table);
  std::vector<std::size_t> places;
  for (const auto& [name, expr] : statement.set) {
    const std::size_t place = column_index(table, name);
    if (place == table.key) {
      throw Error("the primary key cannot be changed");
    }
    if (std::ranges::find(places, place) != places.end()) {
      throw Error("column " + name + " is set twice");
    }
    require_type(table, expr, table.columns[place]);
    places.push_back(place);
  }
  std::vector<Row> rows;  // collected first, because a scan must not change the tree
  search(table, statement.where, [&](const Row& row) {
    rows.push_back(row);
    return true;
  });
  for (const Row& row : rows) {
    Row changed = row;
    for (std::size_t i = 0; i < places.size(); ++i) {
      changed[places[i]] = evaluate(table, statement.set[i].second, row);
    }
    tree(table).update(std::get<std::int64_t>(row[table.key]), encode_row(table, changed));
  }
  return {.columns = {}, .rows = {}, .message = "Updated " + plural(rows.size(), "row")};
}

QueryResult Database::run(const Delete& statement) {
  const Table table = find_table(statement.table);
  std::vector<std::int64_t> keys;
  search(table, statement.where, [&](const Row& row) {
    keys.push_back(std::get<std::int64_t>(row[table.key]));
    return true;
  });
  for (const std::int64_t key : keys) {
    tree(table).erase(key);
  }
  return {.columns = {}, .rows = {}, .message = "Deleted " + plural(keys.size(), "row")};
}

void Database::check() {
  const Pager::Quiet quiet(pager_);
  std::set<PageId> pages{0};
  catalog_.check(pages);
  for (const Table& table : tables()) {
    tree(table).check(pages);
  }
  for (PageId id = pager_.read(0).link(); id != 0; id = pager_.read(id).link()) {
    if (!pages.insert(id).second || pager_.read(id).type() != PageType::kFree) {
      throw Corrupt("page " + std::to_string(id) + " is both free and in use");
    }
  }
  const PageId count = pager_.page_count();
  if (pages.size() != count || *pages.rbegin() != count - 1) {
    throw Corrupt("some pages are neither free nor in use");
  }
}

}  // namespace crashdb
