#include "sql.h"

#include <algorithm>
#include <array>
#include <charconv>

namespace crashdb {
namespace {

enum class Kind : std::uint8_t { kWord, kNumber, kString, kSymbol, kEnd };

struct Token {
  Kind kind{};
  std::string text;  // words in lower case, strings without quotes
  std::size_t begin = 0;
  std::size_t end = 0;
};

bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_word(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || is_digit(c);
}
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

std::vector<Token> tokenize(std::string_view sql) {
  std::vector<Token> tokens;
  std::size_t i = 0;
  while (i < sql.size()) {
    const char c = sql[i];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      ++i;
      continue;
    }
    if (sql.substr(i, 2) == "--") {
      i = std::min(sql.find('\n', i), sql.size());
      continue;
    }
    Token token{.kind = Kind::kSymbol, .text = {}, .begin = i};
    if (c == '\'') {
      token.kind = Kind::kString;
      for (++i;; ++i) {
        if (i >= sql.size()) {
          throw Error("a string is missing its closing quote");
        }
        if (sql[i] == '\'') {
          if (sql.substr(i, 2) != "''") {
            break;
          }
          ++i;  // '' stands for one quote
        }
        token.text += sql[i];
      }
      ++i;
    } else if (is_word(c)) {
      token.kind = is_digit(c) ? Kind::kNumber : Kind::kWord;
      for (; i < sql.size() && is_word(sql[i]); ++i) {
        token.text += lower(sql[i]);
      }
    } else {
      const std::string_view two = sql.substr(i, 2);
      const bool pair = two == "<=" || two == ">=" || two == "<>" || two == "!=";
      if (!pair && std::string_view("(),;*=<>+-").find(c) == std::string_view::npos) {
        throw Error(std::string("unexpected character '") + c + "'");
      }
      token.text = pair ? two : two.substr(0, 1);
      i += token.text.size();
    }
    token.end = i;
    tokens.push_back(std::move(token));
  }
  tokens.push_back({.kind = Kind::kEnd, .text = {}, .begin = sql.size(), .end = sql.size()});
  return tokens;
}

constexpr std::array<std::string_view, 19> kReserved = {
    "and",  "by",    "create", "delete", "drop",   "from",  "insert", "into",  "key", "limit",
    "null", "order", "primary", "select", "set",   "table", "update", "values", "where"};

class Parser {
 public:
  explicit Parser(std::string_view sql) : sql_(sql), tokens_(tokenize(sql)) {}

  Statement statement() {
    Statement result = body();
    accept(";");
    if (peek().kind != Kind::kEnd) {
      fail("the end of the statement");
    }
    return result;
  }

 private:
  Statement body() {
    if (accept("create")) {
      expect("table");
      return create_table();
    }
    if (accept("drop")) {
      expect("table");
      return DropTable{name("a table name")};
    }
    if (accept("insert")) {
      expect("into");
      return insert();
    }
    if (accept("select")) {
      return select();
    }
    if (accept("update")) {
      return update();
    }
    if (accept("delete")) {
      expect("from");
      Delete result{.table = name("a table name"), .where = {}};
      result.where = where();
      return result;
    }
    if (accept("begin")) {
      return Begin{};
    }
    if (accept("commit")) {
      return Commit{};
    }
    if (accept("rollback")) {
      return Rollback{};
    }
    if (accept("checkpoint")) {
      return Checkpoint{};
    }
    fail("SELECT, INSERT, UPDATE, DELETE, CREATE TABLE, DROP TABLE, BEGIN, COMMIT, ROLLBACK or "
         "CHECKPOINT");
  }

  CreateTable create_table() {
    CreateTable result{.name = name("a table name"), .columns = {}, .key = 0};
    bool has_key = false;
    expect("(");
    do {
      Column column{.name = name("a column name"), .type = {}};
      if (accept("int") || accept("integer") || accept("bigint")) {
        column.type = Type::kInt;
      } else if (accept("text")) {
        column.type = Type::kText;
      } else {
        fail("a type, INT or TEXT");
      }
      for (const Column& other : result.columns) {
        if (other.name == column.name) {
          throw Error("column " + column.name + " appears twice");
        }
      }
      if (accept("primary")) {
        expect("key");
        if (has_key || column.type != Type::kInt) {
          throw Error("a table needs exactly one INT PRIMARY KEY column");
        }
        has_key = true;
        result.key = result.columns.size();
      }
      result.columns.push_back(std::move(column));
    } while (accept(","));
    expect(")");
    if (!has_key) {
      throw Error("a table needs exactly one INT PRIMARY KEY column");
    }
    return result;
  }

  Insert insert() {
    Insert result{.table = name("a table name"), .columns = {}, .rows = {}};
    if (accept("(")) {
      do {
        result.columns.push_back(name("a column name"));
      } while (accept(","));
      expect(")");
    }
    expect("values");
    do {
      expect("(");
      std::vector<Expr> row;
      do {
        row.push_back(expr());
      } while (accept(","));
      expect(")");
      result.rows.push_back(std::move(row));
    } while (accept(","));
    return result;
  }

  Select select() {
    Select result;
    if (!accept("*")) {
      do {
        result.items.push_back(item());
      } while (accept(","));
    }
    expect("from");
    result.table = name("a table name");
    result.where = where();
    if (accept("order")) {
      expect("by");
      result.order_by = name("a column name");
      result.descending = accept("desc");
      if (!result.descending) {
        accept("asc");
      }
    }
    if (accept("limit")) {
      result.limit = number(false);
    }
    return result;
  }

  SelectItem item() {
    static constexpr std::array<std::pair<std::string_view, Aggregate>, 4> kAggregates = {{
        {"count", Aggregate::kCount},
        {"sum", Aggregate::kSum},
        {"min", Aggregate::kMin},
        {"max", Aggregate::kMax},
    }};
    SelectItem result;
    const std::size_t begin = peek().begin;
    for (const auto& [word, aggregate] : kAggregates) {
      if (peek().kind == Kind::kWord && peek().text == word && tokens_[at_ + 1].text == "(") {
        at_ += 2;
        result.aggregate = aggregate;
        if (aggregate == Aggregate::kCount) {
          expect("*");
        } else {
          result.expr = expr();
        }
        expect(")");
        result.name = source(begin);
        return result;
      }
    }
    result.expr = expr();
    result.name = result.expr.text;
    return result;
  }

  Update update() {
    Update result{.table = name("a table name"), .set = {}, .where = {}};
    expect("set");
    do {
      std::string column = name("a column name");
      expect("=");
      result.set.emplace_back(std::move(column), expr());
    } while (accept(","));
    result.where = where();
    return result;
  }

  std::vector<Condition> where() {
    std::vector<Condition> result;
    if (accept("where")) {
      do {
        Condition condition;
        condition.left = expr();
        condition.op = comparison();
        condition.right = expr();
        result.push_back(std::move(condition));
      } while (accept("and"));
    }
    return result;
  }

  Compare comparison() {
    static constexpr std::array<std::pair<std::string_view, Compare>, 7> kComparisons = {{
        {"=", Compare::kEqual},
        {"<>", Compare::kNotEqual},
        {"!=", Compare::kNotEqual},
        {"<", Compare::kLess},
        {"<=", Compare::kLessEqual},
        {">", Compare::kGreater},
        {">=", Compare::kGreaterEqual},
    }};
    for (const auto& [symbol, compare] : kComparisons) {
      if (accept(symbol)) {
        return compare;
      }
    }
    fail("a comparison such as = or <");
  }

  Expr expr() {
    const std::size_t begin = peek().begin;
    Expr result{.first = operand(), .rest = {}, .text = {}};
    while (peek().kind == Kind::kSymbol && (peek().text == "+" || peek().text == "-")) {
      const char sign = tokens_[at_++].text[0];
      result.rest.emplace_back(sign, operand());
    }
    result.text = source(begin);
    return result;
  }

  Operand operand() {
    if (peek().kind == Kind::kString) {
      return {.column = {}, .literal = tokens_[at_++].text};
    }
    if (accept("-")) {
      return {.column = {}, .literal = number(true)};
    }
    if (peek().kind == Kind::kNumber) {
      return {.column = {}, .literal = number(false)};
    }
    if (peek().kind == Kind::kWord && peek().text == "null") {
      throw Error("NULL is not supported");
    }
    return {.column = name("a value or a column name"), .literal = {}};
  }

  std::int64_t number(bool negative) {
    if (peek().kind != Kind::kNumber) {
      fail("a number");
    }
    const std::string text = (negative ? "-" : "") + tokens_[at_++].text;
    std::int64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error == std::errc::result_out_of_range) {
      throw Error("the number " + text + " is too large");
    }
    if (end != text.data() + text.size()) {
      throw Error("'" + text + "' is not a whole number");
    }
    return value;
  }

  std::string name(const char* expected) {
    if (peek().kind != Kind::kWord || std::ranges::find(kReserved, peek().text) != kReserved.end()) {
      fail(expected);
    }
    return tokens_[at_++].text;
  }

  const Token& peek() const { return tokens_[at_]; }
  bool accept(std::string_view text) {
    if ((peek().kind == Kind::kWord || peek().kind == Kind::kSymbol) && peek().text == text) {
      ++at_;
      return true;
    }
    return false;
  }
  void expect(std::string_view text) {
    if (!accept(text)) {
      std::string upper(text);
      std::ranges::transform(upper, upper.begin(), [](char c) {
        return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
      });
      fail(upper);
    }
  }
  std::string source(std::size_t begin) const {
    return std::string(sql_.substr(begin, tokens_[at_ - 1].end - begin));
  }
  [[noreturn]] void fail(const std::string& expected) const {
    const Token& token = peek();
    const std::string found =
        token.kind == Kind::kEnd
            ? "the statement ends"
            : "found '" + std::string(sql_.substr(token.begin, token.end - token.begin)) + "'";
    throw Error("expected " + expected + ", but " + found);
  }

  std::string_view sql_;
  std::vector<Token> tokens_;
  std::size_t at_ = 0;
};

}  // namespace

Statement parse(std::string_view sql) { return Parser(sql).statement(); }

std::vector<std::string> split_statements(std::string_view script) {
  std::vector<std::string> statements;
  const std::vector<Token> tokens = tokenize(script);
  std::optional<std::size_t> begin;
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    const Token& token = tokens[i];
    const bool end = token.kind == Kind::kEnd || (token.kind == Kind::kSymbol && token.text == ";");
    if (!end && !begin) {
      begin = token.begin;
    }
    if (end && begin) {
      statements.emplace_back(script.substr(*begin, tokens[i - 1].end - *begin));
      begin.reset();
    }
  }
  return statements;
}

}  // namespace crashdb
