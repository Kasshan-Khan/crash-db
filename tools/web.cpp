// What the web page can ask of the engine. Every answer is JSON, because the page only displays it.

#include <emscripten/emscripten.h>

#include <algorithm>
#include <memory>
#include <random>
#include <string>

#include "database.h"

namespace {

using namespace crashdb;

// Small enough that a transaction over a few dozen rows no longer fits in the cache. Its pages then
// reach the disk before it commits, and recovery has something to undo.
constexpr Options kOptions{.cache_pages = 6, .checkpoint_bytes = 12 * 1024};

constexpr std::array kEventNames = {"read",  "write", "syncData", "record", "syncLog", "checkpoint",
                                    "split", "merge", "balance",  "redo",   "undo"};
constexpr std::array kPageNames = {"free", "meta", "leaf", "interior"};
constexpr std::array kRecordNames = {"", "begin", "change", "undo", "commit", "rollback"};

std::string quoted(const std::string& text) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out = "\"";
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (byte < 0x20) {
      out += std::string("\\u00") + kHex[byte >> 4] + kHex[byte & 15];
    } else {
      out += c;
    }
  }
  return out + '"';
}

template <class Items, class Write>
std::string list(const Items& items, Write write) {
  std::string out = "[";
  for (const auto& item : items) {
    out += (out.size() == 1 ? "" : ",") + write(item);
  }
  return out + "]";
}

std::string number(std::uint64_t value) { return std::to_string(value); }
std::string truth(bool value) { return value ? "true" : "false"; }

// Integers are sent as text, since JavaScript numbers cannot hold all 64 bits.
std::string json(const Value& value) {
  if (const auto* integer = std::get_if<std::int64_t>(&value)) {
    return quoted(std::to_string(*integer));
  }
  const auto* text = std::get_if<std::string>(&value);
  return text != nullptr ? quoted(*text) : "null";
}

std::string json(const Event& event) {
  return "{\"kind\":" + quoted(kEventNames[static_cast<std::size_t>(event.kind)]) +
         ",\"page\":" + number(event.page) + ",\"other\":" + number(event.other) +
         ",\"lsn\":" + number(event.lsn) + "}";
}

std::string json(const std::vector<Record>& records, Lsn end, Lsn synced_end) {
  std::string out = "[";
  for (std::size_t i = 0; i < records.size(); ++i) {
    const Record& record = records[i];
    const Lsn next = i + 1 < records.size() ? records[i + 1].lsn : end;
    out += std::string(i == 0 ? "" : ",") + "{\"lsn\":" + number(record.lsn) +
           ",\"type\":" + quoted(kRecordNames[static_cast<std::size_t>(record.type)]) +
           ",\"txn\":" + number(record.txn) + ",\"page\":" + number(record.page) +
           ",\"copy\":" + truth(record.base == Base::kImage) + ",\"bytes\":" +
           number(next - record.lsn) + ",\"synced\":" + truth(record.lsn < synced_end) + "}";
  }
  return out + "]";
}

class Machine {
 public:
  Machine() { start(); }

  // Runs one statement. The answer has a result, an error, or powerCut.
  std::string run(const std::string& sql) {
    events_.clear();
    std::string outcome;
    try {
      const QueryResult result = db_->execute(sql);
      outcome = "\"columns\":" + list(result.columns, quoted) + ",\"rows\":" +
                list(result.rows,
                     [](const Row& row) {
                       return list(row, [](const Value& value) { return json(value); });
                     }) +
                ",\"message\":" + quoted(result.message);
    } catch (const Error& e) {
      outcome = "\"error\":" + quoted(e.what());
    } catch (const PowerCut&) {
      const Log& log = db_->pager().log();
      outcome = "\"powerCut\":true,\"log\":" + json(log.records(), log.end(), log.synced_end());
    }
    return "{" + outcome + ",\"events\":" + events() + "}";
  }

  void cut_power() { disk_.cut_power(); }
  void cut_power_after(std::uint64_t operations) { disk_.cut_power_after(operations); }

  // Turns the power back on, but does not start the database yet: what is on the disk now?
  std::string restore_power(std::uint64_t seed, Survival survival) {
    db_.reset();
    std::mt19937_64 random(seed);
    const std::vector<Leftover> leftovers = disk_.restore_power(random, survival);
    Disk copy = disk_;  // opening the log may change it
    Log log(copy);
    const std::vector<Record> records = log.open();
    std::string pages = "[";
    for (PageId id = 0; id < disk_.size(File::kData) / kPageSize; ++id) {
      Page page;
      disk_.read(File::kData, std::uint64_t{id} * kPageSize, page.bytes);
      const char* state = page == Page{} ? "empty" : Pager::intact(page) ? "intact" : "torn";
      pages += (id == 0 ? "" : ",") + quoted(state);
    }
    return "{\"pages\":" + pages + "],\"records\":" + json(records, log.end(), log.end()) +
           ",\"leftovers\":" + list(leftovers, [](const Leftover& leftover) {
             return "{\"file\":" + quoted(leftover.file == File::kData ? "data" : "log") +
                    ",\"sector\":" + number(leftover.sector) +
                    ",\"newest\":" + truth(leftover.newest) + "}";
           }) + "}";
  }

  // Starts the database, which repairs it.
  std::string start() {
    events_.clear();
    db_ = std::make_unique<Database>(disk_, kOptions,
                                     [this](const Event& event) { events_.push_back(event); });
    db_->check();
    const Recovery& recovery = db_->pager().recovery();
    return "{\"records\":" + number(recovery.records) + ",\"redone\":" + number(recovery.redone) +
           ",\"undone\":" + number(recovery.undone) + ",\"unfinished\":" +
           number(recovery.unfinished) + ",\"events\":" + events() + "}";
  }

  // Memory, log and disk of the running database, and the trees of its tables.
  std::string state() {
    Pager& pager = db_->pager();
    const Pager::Quiet quiet(pager);
    const Log& log = pager.log();
    std::vector<std::string> pages;
    for (PageId id = 0; id < pager.page_count(); ++id) {
      std::string unsynced;
      for (std::uint64_t i = 0; i < kPageSize / kSectorSize; ++i) {
        unsynced += disk_.synced(File::kData, id * (kPageSize / kSectorSize) + i) ? '0' : '1';
      }
      pages.push_back("{\"type\":" + quoted(kPageNames[static_cast<std::size_t>(
                                           pager.read(id).type())]) +
                      ",\"cached\":" + truth(pager.cached(id)) + ",\"dirty\":" +
                      truth(pager.dirty(id)) + ",\"unsynced\":" + quoted(unsynced) + "}");
    }
    return "{\"transaction\":" + truth(pager.in_transaction()) + ",\"pages\":" +
           list(pages, [](const std::string& page) { return page; }) +
           ",\"log\":" + json(log.records(), log.end(), log.synced_end()) +
           ",\"logLimit\":" + number(kOptions.checkpoint_bytes) + ",\"tables\":" + tables() + "}";
  }

 private:
  std::string tables() {
    return list(db_->tables(), [&](const Table& table) {
      return "{\"name\":" + quoted(table.name) + ",\"nodes\":" +
             list(db_->tree(table).nodes(), [](const BTree::NodeView& node) {
               return "{\"page\":" + number(node.page) + ",\"depth\":" + number(node.depth) +
                      ",\"leaf\":" + truth(node.leaf) + ",\"used\":" +
                      number(node.used * 100 / Node::kCapacity) + ",\"keys\":" +
                      list(node.keys, [](std::int64_t key) {
                        return quoted(std::to_string(key));
                      }) +
                      ",\"children\":" +
                      list(node.children, [](PageId child) { return number(child); }) + "}";
             }) + "}";
    });
  }

  std::string events() const {
    return list(events_, [](const Event& event) { return json(event); });
  }

  Disk disk_;
  std::vector<Event> events_;
  std::unique_ptr<Database> db_;
};

}  // namespace

// The page has one machine at a time. An answer stays valid until the next call.
static std::unique_ptr<Machine> machine;
static std::string answer;

static const char* reply(std::string json) {
  answer = std::move(json);
  return answer.c_str();
}

extern "C" {
EMSCRIPTEN_KEEPALIVE void machine_new() { machine = std::make_unique<Machine>(); }
EMSCRIPTEN_KEEPALIVE const char* machine_run(const char* sql) { return reply(machine->run(sql)); }
EMSCRIPTEN_KEEPALIVE const char* machine_state() { return reply(machine->state()); }
EMSCRIPTEN_KEEPALIVE void machine_cut_power() { machine->cut_power(); }
EMSCRIPTEN_KEEPALIVE void machine_cut_power_after(unsigned operations) {
  machine->cut_power_after(operations);
}
EMSCRIPTEN_KEEPALIVE const char* machine_restore_power(unsigned seed, unsigned survival) {
  return reply(machine->restore_power(seed, static_cast<Survival>(survival)));
}
EMSCRIPTEN_KEEPALIVE const char* machine_start() { return reply(machine->start()); }
EMSCRIPTEN_KEEPALIVE const char* machine_split(const char* script) {
  try {
    return reply(list(split_statements(script), quoted));
  } catch (const Error& e) {
    return reply("{\"error\":" + quoted(e.what()) + "}");
  }
}
}
