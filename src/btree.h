#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <set>
#include <vector>

#include "pager.h"

namespace crashdb {

// A B+ tree of values sorted by an integer key. The root keeps its page for good, so nobody has to
// be told when the tree grows or shrinks.
class BTree {
 public:
  static constexpr std::int64_t kSmallest = std::numeric_limits<std::int64_t>::min();
  static constexpr std::int64_t kLargest = std::numeric_limits<std::int64_t>::max();

  // Returns false to stop. It must not change the tree.
  using Visitor = std::function<bool(std::int64_t key, ByteView value)>;

  struct NodeView {
    PageId page = 0;
    std::size_t depth = 0;
    bool leaf = true;
    std::size_t used = 0;  // bytes, out of Node::kCapacity
    std::vector<std::int64_t> keys;
    std::vector<PageId> children;
  };

  BTree(Pager& pager, PageId root) : pager_(pager), root_(root) {}
  static PageId create(Pager& pager);
  void destroy();

  std::optional<Buffer> find(std::int64_t key);
  // False if the key exists.
  bool insert(std::int64_t key, ByteView value);
  bool erase(std::int64_t key);
  // The key has to exist.
  void update(std::int64_t key, ByteView value);
  // Visits the keys from `low` to `high`, both included.
  void scan(std::int64_t low, std::int64_t high, const Visitor& visit);

  // All nodes, parents before their children and from left to right.
  std::vector<NodeView> nodes();
  // Throws Corrupt if the tree is not in order. Adds its pages to `pages`.
  void check(std::set<PageId>& pages);

 private:
  struct Step {
    PageId page = 0;
    std::size_t child = 0;  // the one we followed
  };
  using Path = std::vector<Step>;

  Path descend(std::int64_t key);
  void add_cell(Path path, std::size_t i, const Buffer& cell);
  void refill(Path path);
  void collect(PageId id, std::size_t depth, std::vector<NodeView>& out);

  Pager& pager_;
  PageId root_;
};

}  // namespace crashdb
