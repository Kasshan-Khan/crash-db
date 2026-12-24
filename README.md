# Crash DB

A small SQL database that you can crash on purpose. **[Try it in your browser](https://kasshan-khan.github.io/crash-db/)**

It keeps its tables in B+ trees and writes every change to a log first. Cut the power in the middle of a
write, and it repairs itself: everything that was committed is there, and nothing unfinished is.

The database is written in C++20 without any libraries. It runs on a simulated disk that behaves like a real one
when the power goes: some of the last writes survive, some don't, and a page can end up half old and half new.

The web page shows the B+ tree, the log and the disk while you work. Pull the plug and step through the recovery.
It is a static site: the database is compiled to WebAssembly and runs in the browser.

## The web page

You need [Emscripten](https://emscripten.org/docs/getting_started/downloads.html), CMake and Ninja to build it:

```bash
emcmake cmake -S . -B build-web -G Ninja && cmake --build build-web
```

This puts the engine into `web/engine`. Then serve the `web` folder and open http://localhost:5200:

```bash
python -m http.server 5200 --directory web
```

To put it online, push the repository to GitHub and set **Settings > Pages > Source** to **GitHub Actions**. Every
push to `main` then runs all tests and publishes the page if they pass.

## The shell

On Windows with g++ (MSYS2):

```powershell
g++ -std=c++20 -O2 -static -Isrc src/*.cpp tools/shell.cpp -o crash-db.exe
.\crash-db.exe
```

On Linux with CMake:

```bash
cmake -S . -B build && cmake --build build -j
./build/shell
```

Then move some money and pull the plug halfway:

```sql
CREATE TABLE accounts (id INT PRIMARY KEY, balance INT);
INSERT INTO accounts VALUES (1, 100), (2, 100);
.trace
BEGIN;
UPDATE accounts SET balance = balance - 30 WHERE id = 1;
.crash
SELECT * FROM accounts;
```

`.crash 3` cuts the power at the third disk operation from now, so it can hit a commit in the middle.
`.tree accounts` shows the tree, and `.help` lists the rest.

## What it can do

- `CREATE TABLE`, `DROP TABLE`, `INSERT`, `SELECT`, `UPDATE`, `DELETE`
- `WHERE` with `AND`, `ORDER BY`, `LIMIT`, `COUNT(*)`, `SUM`, `MIN`, `MAX`, and `+` and `-`
- `BEGIN`, `COMMIT`, `ROLLBACK`, `CHECKPOINT`

It leaves out joins, `NULL`, further indexes and parallel transactions. Every table has one `INT PRIMARY KEY`
column, and a row holds up to 112 bytes besides it. Pages are 512 bytes, an eighth of the usual size, so that a
few rows are enough to split one.

## Tests

```bash
ctest --test-dir build -j 3 --output-on-failure
```

| Test | What it checks |
|---|---|
| `storage` | The disk, the log, and the B+ tree against `std::map` |
| `sql` | Results, error messages, and that a failed statement changes nothing |
| `crash` | Power cuts at every write and sync of a series of money transfers, then during random work, and also during recovery |

`node tests/web_test.mjs` runs the compiled engine through the same calls as the web page. Build the page first.

`CRASH_RUNS=5000` makes the last one run longer, and `CRASH_SEED=301` starts it at another seed. A failure prints
its seed. `-DSANITIZE=ON` adds checks for memory errors and undefined behaviour.

## Where things are

| File | Contents |
|---|---|
| `src/disk` | The simulated disk and its power cuts |
| `src/log` | The write-ahead log |
| `src/pager` | Page cache, transactions and recovery |
| `src/page.h` | How a page is laid out |
| `src/btree` | The B+ tree |
| `src/sql` | The SQL parser |
| `src/database` | Runs statements |
| `tools/web.cpp` | What the web page can ask of the engine |
| `web` | The page: `app.js` runs it, `view.js` draws, `recovery.js` explains a crash |

Why it is built this way: [docs/design.md](docs/design.md).
