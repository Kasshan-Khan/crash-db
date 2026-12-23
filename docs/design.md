# How it works, and why

```
SQL text ─> parser ─> database ─> B+ tree ─> pager ─┬─> log   (first)
                                                    └─> pages (later)
```

## What a power cut does

A disk confirms a write long before it is safe. Only `sync` guarantees that it is. If the power goes before
that, each 64-byte sector ends up as any of the versions it had since the last sync, independently of the
others. Two things follow:

- A page can be **torn**: half old, half new.
- **Order means nothing.** A later write can survive while an earlier one is lost.

The simulated disk does exactly this, and picks the survivors at random.

## Four rules

| Rule | Without it |
|---|---|
| A changed page is written only after its log records are synced | An unfinished change is on the disk, and nothing says how to undo it |
| A commit is confirmed only after its log record is synced | A confirmed transaction can vanish |
| The first change to a page after a checkpoint puts a copy of the whole page in the log | A torn page cannot be repaired |
| The log starts over only after all pages are synced | Changes exist neither in the log nor on the disk |

Pages themselves can be written at any time, before or after their transaction commits. This is why recovery has
to both redo and undo.

## Recovery

1. **Read the log** up to the first record that is incomplete. Every record has a checksum and its own position,
   so torn records and leftovers from before the last checkpoint are recognised.
2. **Erase what comes after.** A lost record can be followed by one that survived. If a new record happened
   to fill the gap exactly, the old one behind it would count again.
3. **Redo everything**, including the unfinished transaction. Undoing expects the pages exactly as that
   transaction left them.
4. **Undo the unfinished transaction**, last change first. Each undo is logged too and names the next change to
   undo. If the power goes during recovery, the next attempt continues from there.
5. **Checkpoint**, so the work is not repeated.

`ROLLBACK` uses the same undo. So does a statement that fails halfway, which takes back only its own changes.

### Compared with ARIES

ARIES, the usual method, stores in every page the position of its last change, to skip what is already there.
Here, redo always starts from the full copy in the log, so pages need no position and recovery never reads a page
that might be torn. The price is a longer log, and more to redo.

ARIES also takes checkpoints while transactions run. Here they wait until none is open, so a long transaction
makes the log grow.

## Changes are logged as bytes

The log stores which bytes of which page changed, before and after. The pager finds them by comparing the page
before and after the edit. The B+ tree therefore knows nothing about the log, and splits, page allocation and
`CREATE TABLE` are all recoverable without extra code.

This only works because one transaction runs at a time. With several, undoing bytes could overwrite another
transaction's change to the same page.

## The B+ tree

- Rows are stored in the leaves, sorted by primary key. There is no separate table file.
- The leaves are linked, so reading a range goes down the tree once and then sideways.
- The root never moves to another page. When it splits, its contents move to two new pages below it.
- A cell takes at most a quarter of a page. This guarantees that both halves of a split are more than a third full.
- A page that falls below a third is merged with its neighbour, or takes some of its cells if both don't fit in one.

## The page

The engine runs in the browser as WebAssembly, so the site is a folder of static files. `tools/web.cpp` answers in JSON,
and the page only draws the answers. It never decides what survived or what gets repaired.

Showing the database must not change it. The cache holds only 6 pages, so reading a tree in the usual way would push
other pages out, write them to the disk and maybe set off a planned power cut. While the page looks, reads
therefore bypass the cache.

The small cache has a purpose too. A transaction that changes every row does not fit in it, so some of its pages
reach the disk before it commits. Otherwise there would be nothing to undo after a crash.

## How it is tested

The crash test does not look at how recovery works, only at the result. It runs statements, keeps track of
what must be there, cuts the power and compares. When the cut hits a commit, the state before and the state after
are both right, because nobody was told how it ended. Anything in between is a bug.

It also checks that every page is used exactly once, so a leaked page fails the test as well.

The tests were tested too: the code was broken on purpose in twelve ways, among them each of the four rules, and
the tests caught every one.
