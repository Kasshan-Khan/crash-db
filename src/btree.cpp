#include "btree.h"

#include <cstdlib>
#include <string>

namespace crashdb {
namespace {

using Cells = std::vector<Buffer>;

void append_cells(Cells& cells, const Node& node) {
  for (std::size_t i = 0; i < node.count(); ++i) {
    const ByteView bytes = node.bytes(i);
    cells.emplace_back(bytes.begin(), bytes.end());
  }
}

std::size_t space(const Cells& cells) {
  std::size_t sum = 0;
  for (const Buffer& cell : cells) {
    sum += cell.size() + Node::kSlot;
  }
  return sum;
}

Page build(PageType type, PageId link, std::span<const Buffer> cells) {
  Page page;
  Node node(page);
  node.format(type, link);
  for (std::size_t i = 0; i < cells.size(); ++i) {
    node.insert(i, cells[i]);
  }
  return page;
}

struct Halves {
  Page left;
  Page right;
  std::int64_t separator = 0;  // the smallest key that belongs to the right
};

// Shares cells between two pages as evenly as possible. `link` is the leaf behind both, or the
// leftmost child. In an interior node the middle cell moves up: its key becomes the separator and
// its child the right half's leftmost one.
Halves halve(PageType type, PageId link, const Cells& cells) {
  const bool leaf = type == PageType::kLeaf;
  const std::size_t total = space(cells);
  std::size_t middle = 1;
  std::size_t best = total;
  std::size_t left = 0;
  for (std::size_t i = 1; i + (leaf ? 0 : 1) < cells.size(); ++i) {
    left += cells[i - 1].size() + Node::kSlot;
    const std::size_t right = total - left - (leaf ? 0 : cells[i].size() + Node::kSlot);
    const std::size_t gap = left > right ? left - right : right - left;
    if (gap < best) {
      best = gap;
      middle = i;
    }
  }
  const std::span<const Buffer> all(cells);
  const std::uint8_t* middle_cell = cells[middle].data();
  Halves halves;
  halves.separator = load<std::int64_t>(middle_cell);
  if (leaf) {
    halves.left = build(type, 0, all.first(middle));  // the caller links it to the right half
    halves.right = build(type, link, all.subspan(middle));
  } else {
    halves.left = build(type, link, all.first(middle));
    halves.right = build(type, load<PageId>(middle_cell + 8), all.subspan(middle + 1));
  }
  return halves;
}

[[noreturn]] void broken(PageId page, const char* what) {
  throw Corrupt("page " + std::to_string(page) + ": " + what);
}

}  // namespace

PageId BTree::create(Pager& pager) { return pager.allocate(build(PageType::kLeaf, 0, {})); }

void BTree::destroy() {
  for (const NodeView& node : nodes()) {
    pager_.release(node.page);
  }
}

BTree::Path BTree::descend(std::int64_t key) {
  Path path{{.page = root_, .child = 0}};
  while (true) {
    Page page = pager_.read(path.back().page);
    const Node node(page);
    if (node.leaf()) {
      return path;
    }
    path.back().child = node.child_for(key);
    path.push_back({.page = node.child(path.back().child), .child = 0});
  }
}

std::optional<Buffer> BTree::find(std::int64_t key) {
  std::optional<Buffer> found;
  scan(key, key, [&](std::int64_t, ByteView value) {
    found.emplace(value.begin(), value.end());
    return false;
  });
  return found;
}

void BTree::scan(std::int64_t low, std::int64_t high, const Visitor& visit) {
  PageId id = descend(low).back().page;
  while (id != 0) {
    Page page = pager_.read(id);
    const Node node(page);
    for (std::size_t i = node.lower_bound(low); i < node.count(); ++i) {
      if (node.key(i) > high || !visit(node.key(i), node.value(i))) {
        return;
      }
    }
    id = page.link();
  }
}

bool BTree::insert(std::int64_t key, ByteView value) {
  if (value.size() > Node::kMaxValue) {
    throw std::logic_error("the value does not fit in a cell");
  }
  Path path = descend(key);
  Page page = pager_.read(path.back().page);
  const Node node(page);
  const std::size_t i = node.lower_bound(key);
  if (i < node.count() && node.key(i) == key) {
    return false;
  }
  add_cell(std::move(path), i, leaf_cell(key, value));
  return true;
}

// Adds a cell to the last page of the path. If it is full, the page splits, and the parent gets a
// cell for the new half.
void BTree::add_cell(Path path, std::size_t i, const Buffer& cell) {
  const PageId id = path.back().page;
  Page page = pager_.read(id);
  const Node node(page);
  if (node.fits(cell)) {
    pager_.edit(id, [&](Page& p) { Node(p).insert(i, cell); });
    return;
  }

  Cells cells;
  append_cells(cells, node);
  cells.insert(cells.begin() + static_cast<std::ptrdiff_t>(i), cell);
  Halves halves = halve(page.type(), page.link(), cells);
  const PageId right = pager_.allocate(halves.right);
  if (node.leaf()) {
    halves.left.set_link(right);
  }
  const Buffer entry = interior_cell(halves.separator, right);
  path.pop_back();
  if (path.empty()) {
    const PageId left = pager_.allocate(halves.left);
    pager_.edit(root_, [&](Page& p) { p = build(PageType::kInterior, left, {&entry, 1}); });
    pager_.report({.kind = EventKind::kSplit, .page = left, .other = right});
    return;
  }
  pager_.edit(id, [&](Page& p) { p = halves.left; });
  pager_.report({.kind = EventKind::kSplit, .page = id, .other = right});
  const std::size_t at = path.back().child;
  add_cell(std::move(path), at, entry);
}

bool BTree::erase(std::int64_t key) {
  Path path = descend(key);
  const PageId id = path.back().page;
  Page page = pager_.read(id);
  const Node node(page);
  const std::size_t i = node.lower_bound(key);
  if (i == node.count() || node.key(i) != key) {
    return false;
  }
  pager_.edit(id, [&](Page& p) { Node(p).erase(i); });
  refill(std::move(path));
  return true;
}

// If the last page of the path has become too empty, merges it with a neighbour or takes some of
// the neighbour's cells.
void BTree::refill(Path path) {
  const PageId id = path.back().page;
  Page page = pager_.read(id);
  const Node node(page);
  path.pop_back();
  if (path.empty()) {
    if (!node.leaf() && node.count() == 0) {  // one child left: it takes the root's place
      const PageId child = node.child(0);
      const Page content = pager_.read(child);
      pager_.edit(root_, [&](Page& p) { p = content; });
      pager_.release(child);
      pager_.report({.kind = EventKind::kMerge, .page = root_, .other = child});
    }
    return;
  }
  if (node.used() >= Node::kMinUsed) {
    return;
  }

  const PageId parent_id = path.back().page;
  Page parent_page = pager_.read(parent_id);
  const Node parent(parent_page);
  const std::size_t at = path.back().child == 0 ? 0 : path.back().child - 1;
  const PageId left_id = parent.child(at);
  const PageId right_id = parent.child(at + 1);
  Page left = pager_.read(left_id);
  Page right = pager_.read(right_id);

  Cells cells;
  append_cells(cells, Node(left));
  if (!node.leaf()) {
    cells.push_back(interior_cell(parent.key(at), right.link()));
  }
  append_cells(cells, Node(right));
  const PageId link = node.leaf() ? right.link() : left.link();

  if (space(cells) <= Node::kCapacity) {
    pager_.edit(left_id, [&](Page& p) { p = build(page.type(), link, cells); });
    pager_.release(right_id);
    pager_.edit(parent_id, [&](Page& p) { Node(p).erase(at); });
    pager_.report({.kind = EventKind::kMerge, .page = left_id, .other = right_id});
    refill(std::move(path));
    return;
  }
  Halves halves = halve(page.type(), link, cells);
  if (node.leaf()) {
    halves.left.set_link(right_id);
  }
  pager_.edit(left_id, [&](Page& p) { p = halves.left; });
  pager_.edit(right_id, [&](Page& p) { p = halves.right; });
  pager_.edit(parent_id, [&](Page& p) { Node(p).set_key(at, halves.separator); });
  pager_.report({.kind = EventKind::kBalance, .page = left_id, .other = right_id});
}

void BTree::update(std::int64_t key, ByteView value) {
  const PageId id = descend(key).back().page;
  Page page = pager_.read(id);
  const Node node(page);
  const std::size_t i = node.lower_bound(key);
  if (i == node.count() || node.key(i) != key) {
    throw std::logic_error("cannot update a key that does not exist");
  }
  if (node.value(i).size() == value.size()) {
    pager_.edit(id, [&](Page& p) { Node(p).overwrite(i, value); });
  } else {
    erase(key);
    insert(key, value);
  }
}

std::vector<BTree::NodeView> BTree::nodes() {
  std::vector<NodeView> out;
  collect(root_, 0, out);
  return out;
}

void BTree::collect(PageId id, std::size_t depth, std::vector<NodeView>& out) {
  Page page = pager_.read(id);
  const Node node(page);
  NodeView view{.page = id, .depth = depth, .leaf = node.leaf(), .used = node.used()};
  for (std::size_t i = 0; i < node.count(); ++i) {
    view.keys.push_back(node.key(i));
  }
  for (std::size_t i = 0; !node.leaf() && i <= node.count(); ++i) {
    view.children.push_back(node.child(i));
  }
  const std::vector<PageId> children = view.children;
  out.push_back(std::move(view));
  for (const PageId child : children) {
    collect(child, depth + 1, out);
  }
}

void BTree::check(std::set<PageId>& pages) {
  std::optional<std::size_t> leaf_depth;
  PageId next_leaf = 0;
  const std::function<void(PageId, std::size_t, std::int64_t, std::int64_t)> visit =
      [&](PageId id, std::size_t depth, std::int64_t low, std::int64_t high) {
        if (!pages.insert(id).second) {
          broken(id, "used twice");
        }
        Page page = pager_.read(id);
        const Node node(page);
        if (page.type() != PageType::kLeaf && page.type() != PageType::kInterior) {
          broken(id, "not a tree node");
        }
        if (id != root_ && node.used() < Node::kMinUsed) {
          broken(id, "too empty");
        }
        std::size_t used = 0;
        for (std::size_t i = 0; i < node.count(); ++i) {
          used += node.bytes(i).size() + Node::kSlot;
          if (node.key(i) < low || node.key(i) > high ||
              (i > 0 && node.key(i) <= node.key(i - 1))) {
            broken(id, "keys out of order");
          }
        }
        if (used != node.used()) {
          broken(id, "wrong amount of free space");
        }
        if (node.leaf()) {
          if (leaf_depth.value_or(depth) != depth) {
            broken(id, "leaves at different depths");
          }
          if (leaf_depth && next_leaf != id) {
            broken(id, "not linked from the leaf before it");
          }
          leaf_depth = depth;
          next_leaf = page.link();
          return;
        }
        if (node.count() == 0) {
          broken(id, "an interior node without keys");
        }
        for (std::size_t i = 0; i <= node.count(); ++i) {
          visit(node.child(i), depth + 1, i == 0 ? low : node.key(i - 1),
                i == node.count() ? high : node.key(i) - 1);
        }
      };
  visit(root_, 0, kSmallest, kLargest);
  if (next_leaf != 0) {
    broken(next_leaf, "linked behind the last leaf");
  }
}

}  // namespace crashdb
