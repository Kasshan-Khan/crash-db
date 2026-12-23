#include "check.h"
#include "database.h"

using namespace crashdb;

namespace {

std::string show(const Value& value) {
  if (const auto* number = std::get_if<std::int64_t>(&value)) {
    return std::to_string(*number);
  }
  const auto* text = std::get_if<std::string>(&value);
  return text != nullptr ? *text : "NULL";
}

struct Fixture {
  Disk disk;
  Database db{disk, {.cache_pages = 4}};

  Fixture() {
    run("CREATE TABLE people (id INT PRIMARY KEY, name TEXT, age INT)");
    run("INSERT INTO people VALUES (3, 'Mira', 31), (1, 'Jonas', 25), (2, 'Ada', 25)");
  }
  // Rows as "1,Jonas,25 2,Ada,25".
  std::string run(std::string_view sql) {
    std::string out;
    for (const Row& row : db.execute(sql).rows) {
      out += out.empty() ? "" : " ";
      for (std::size_t i = 0; i < row.size(); ++i) {
        out += (i == 0 ? "" : ",") + show(row[i]);
      }
    }
    return out;
  }
  std::string error(std::string_view sql) {
    try {
      db.execute(sql);
    } catch (const Error& e) {
      return e.what();
    }
    return "no error";
  }
};

void selects() {
  Fixture f;
  check::equal(f.run("SELECT * FROM people"), "1,Jonas,25 2,Ada,25 3,Mira,31");
  check::equal(f.run("select NAME from People where ID = 2;"), "Ada");
  check::equal(f.run("SELECT id FROM people WHERE id > 1 AND id <= 3"), "2 3");
  check::equal(f.run("SELECT id FROM people WHERE 2 > id"), "1");
  check::equal(f.run("SELECT id FROM people WHERE id = 1 AND id = 2"), "");
  check::equal(f.run("SELECT id FROM people WHERE id > 9223372036854775807"), "");
  check::equal(f.run("SELECT id FROM people WHERE id >= -9223372036854775808"), "1 2 3");
  check::equal(f.run("SELECT name FROM people WHERE name >= 'B' ORDER BY name DESC"), "Mira Jonas");
  check::equal(f.run("SELECT id FROM people ORDER BY age LIMIT 2"), "1 2");
  check::equal(f.run("SELECT id FROM people ORDER BY id DESC LIMIT 1"), "3");
  check::equal(f.run("SELECT id FROM people LIMIT 0"), "");
  check::equal(f.run("SELECT age - 5 + id, name FROM people WHERE age + 1 = 32"), "29,Mira");
  check::equal(f.run("SELECT COUNT(*), SUM(age), MIN(name), MAX(id) FROM people"), "3,81,Ada,3");
  check::equal(f.run("SELECT COUNT(*), SUM(age) FROM people WHERE id > 50"), "0,NULL");
}

void uses_the_key() {
  Fixture f;
  const auto how = [&](std::string_view sql) { return f.db.execute(sql).message; };
  check::equal(how("SELECT * FROM people WHERE id = 2"), "1 row, looked up one key");
  check::equal(how("SELECT * FROM people WHERE id > 1"), "2 rows, read a range of keys");
  check::equal(how("SELECT * FROM people WHERE age = 25"), "2 rows, read the whole table");
}

void changes() {
  Fixture f;
  f.run("UPDATE people SET age = age + 1, name = 'A much longer name than before' WHERE id = 2");
  check::equal(f.run("SELECT * FROM people WHERE id = 2"), "2,A much longer name than before,26");
  f.run("DELETE FROM people WHERE age < 27");
  check::equal(f.run("SELECT id FROM people"), "3");
  f.run("INSERT INTO people (age, id, name) VALUES (-4, 9, 'it''s; -- fine')");
  check::equal(f.run("SELECT name, age FROM people WHERE id = 9"), "it's; -- fine,-4");
  f.run("DROP TABLE people");
  check::equal(f.error("SELECT * FROM people"), "there is no table people");
  f.db.check();
}

void mistakes_change_nothing() {
  Fixture f;
  const std::string before = f.run("SELECT * FROM people");
  const std::pair<const char*, const char*> mistakes[] = {
      {"INSERT INTO people VALUES (7, 'x', 1), (1, 'y', 1)",
       "table people already has a row with id = 1"},
      {"INSERT INTO people VALUES (7, 'x')", "expected 3 values, but found 2"},
      {"INSERT INTO people (id, name) VALUES (7, 'x')", "column age needs a value"},
      {"INSERT INTO people VALUES (7, 8, 9)", "column name is TEXT, but 8 is not"},
      {"INSERT INTO people VALUES (7, 'x', NULL)", "NULL is not supported"},
      {"INSERT INTO people VALUES (7, 'x', age)", "VALUES cannot use columns"},
      {"INSERT INTO people VALUES (99999999999999999999, 'x', 1)",
       "the number 99999999999999999999 is too large"},
      {"UPDATE people SET age = age + 9223372036854775800",
       "the result is too large for an INT"},
      {"UPDATE people SET id = 5", "the primary key cannot be changed"},
      {"UPDATE people SET name = name + 1", "cannot calculate with text in name + 1"},
      {"SELECT * FROM people WHERE name > 5",
       "cannot compare name with 5: one is a number and one is text"},
      {"SELECT SUM(name) FROM people", "cannot add up text in SUM(name)"},
      {"SELECT name, COUNT(*) FROM people",
       "columns and aggregates cannot be mixed, because there is no GROUP BY"},
      {"SELECT * FORM people", "expected FROM, but found 'FORM'"},
      {"SELECT * FROM people WHERE", "expected a value or a column name, but the statement ends"},
      {"SELECT 'open FROM people", "a string is missing its closing quote"},
      {"CREATE TABLE people (id INT PRIMARY KEY)", "table people exists already"},
      {"CREATE TABLE t (id INT)", "a table needs exactly one INT PRIMARY KEY column"},
      {"CREATE TABLE t (id TEXT PRIMARY KEY)", "a table needs exactly one INT PRIMARY KEY column"},
      {"COMMIT", "no transaction is open"},
  };
  for (const auto& [sql, message] : mistakes) {
    check::context = sql;
    check::equal(f.error(sql), message);
    check::equal(f.run("SELECT * FROM people"), before);
  }
  check::context = "a row that is too long";
  const std::string text(Node::kMaxValue - 8 - 1, 'x');  // beside an INT and the text's length
  check::equal(f.error("INSERT INTO people VALUES (8, '" + text + "', 1)"), "no error");
  check::that(f.error("INSERT INTO people VALUES (9, '" + text + "x', 1)")
                  .starts_with("the row is too long"), "expected an error");
  check::that(f.error("INSERT INTO people VALUES (9, '" + std::string(5000, 'x') + "', 1)")
                  .starts_with("the text is too long"), "expected an error");
  f.db.check();
}

void transactions() {
  Fixture f;
  f.run("BEGIN");
  f.run("DELETE FROM people WHERE id = 1");
  f.run("CREATE TABLE more (id INT PRIMARY KEY)");
  f.run("ROLLBACK");
  check::equal(f.run("SELECT id FROM people"), "1 2 3");
  check::equal(f.error("SELECT * FROM more"), "there is no table more");

  f.run("BEGIN");
  f.run("DELETE FROM people WHERE id = 1");
  check::equal(f.error("INSERT INTO people VALUES (4, 'x', 1), (2, 'y', 1)"),
               "table people already has a row with id = 2");
  check::equal(f.error("BEGIN"), "a transaction is already open");
  f.run("COMMIT");
  check::equal(f.run("SELECT id FROM people"), "2 3");
  f.db.check();
}

void survives_a_restart() {
  Disk disk;
  {
    Database db(disk);
    db.execute("CREATE TABLE t (id INT PRIMARY KEY, text TEXT)");
    for (int i = 0; i < 300; ++i) {
      db.execute("INSERT INTO t VALUES (" + std::to_string(i) + ", 'row')");
    }
  }
  Database db(disk);
  db.check();
  check::equal(std::get<std::int64_t>(db.execute("SELECT SUM(id) FROM t").rows[0][0]), 44850);
}

void looking_changes_nothing() {
  std::size_t events = 0;
  Disk disk;
  Database db(disk, {.cache_pages = 2}, [&](const Event&) { ++events; });
  db.execute("CREATE TABLE t (id INT PRIMARY KEY, text TEXT)");
  db.execute("BEGIN");
  for (int i = 0; i < 100; ++i) {
    db.execute("INSERT INTO t VALUES (" + std::to_string(i) + ", 'some text')");
  }
  const std::uint64_t operations = disk.operations();
  events = 0;
  {
    const Pager::Quiet quiet(db.pager());
    check::that(db.tree(db.tables().at(0)).nodes().size() > 5, "the tree should have split");
    db.check();
  }
  check::equal(disk.operations(), operations);
  check::equal(events, 0u);
  db.execute("COMMIT");
  check::that(events > 0, "events have to be reported again");
}

void splits_scripts() {
  const auto parts = split_statements("SELECT ';' FROM t; -- a ; comment\n\n BEGIN ;;COMMIT");
  check::equal(parts.size(), 3u);
  check::equal(parts[0], "SELECT ';' FROM t");
  check::equal(parts[1], "BEGIN");
  check::equal(parts[2], "COMMIT");
}

}  // namespace

int main() {
  return check::run({
      {"selects", selects},
      {"uses the key", uses_the_key},
      {"changes", changes},
      {"mistakes change nothing", mistakes_change_nothing},
      {"transactions", transactions},
      {"survives a restart", survives_a_restart},
      {"looking changes nothing", looking_changes_nothing},
      {"splits scripts", splits_scripts},
  });
}
