import { createMachine } from './machine.js';
import { lostRecords, recoverySteps, summary } from './recovery.js';
import { ACCOUNTS, fillAccounts, ownerName } from './sample.js';
import { drawDisk, drawLog, drawResult, drawTree } from './view.js';

const TOTAL = 'SELECT COUNT(*), SUM(balance) FROM accounts';

const $ = (id) => document.getElementById(id);
const pick = (items) => items[Math.floor(Math.random() * items.length)];
const controls = document.querySelectorAll('.controls button, .controls textarea');

let machine;
let state; // memory, log and disk of the running database
let selected = 'accounts'; // the table whose tree is shown
let checkAfter = null; // a query to repeat once the database is back
let playing = null; // the recovery being shown

// ---- The running database ----

function refresh() {
  const before = state;
  state = machine.state();
  if (!state.tables.some((table) => table.name === selected)) {
    selected = state.tables[0]?.name;
  }
  showTree(before);
  showLog(state.log);
  $('disk').innerHTML = drawDisk(livePages());
}

function showTree(before) {
  const find = (from) => from?.tables.find((table) => table.name === selected);
  const table = find(state);
  $('tree').innerHTML = table
    ? drawTree(table, state.pages, find(before))
    : '<p class="gone">There are no tables. Create one, or start over.</p>';
  if (!before) $('tree').scrollLeft = ($('tree').scrollWidth - $('tree').clientWidth) / 2;
  $('tabs').replaceChildren(
    ...(state.tables.length > 1 ? state.tables : []).map(({ name }) => {
      const tab = button(name, () => {
        selected = name;
        showTree(state);
      });
      tab.setAttribute('aria-pressed', name === selected);
      return tab;
    }),
  );
}

function showLog(records, marks) {
  $('log').innerHTML = drawLog(records, marks);
  $('log-empty').hidden = records.length > 0;
}

function uses() {
  const owner = new Map();
  for (const table of state.tables) {
    for (const node of table.nodes) owner.set(node.page, table.name);
  }
  return state.pages.map(({ type }, id) =>
    type === 'meta' ? 'overview' : type === 'free' ? 'free' : (owner.get(id) ?? 'list of tables'));
}

function livePages() {
  const use = uses();
  return state.pages.map((page, id) => {
    const sectors = [...page.unsynced].map((flag) => (flag === '1' ? 'unsynced' : 'safe'));
    const waiting = sectors.includes('unsynced');
    return {
      status: page.dirty ? 'memory' : 'safe',
      sectors,
      use: use[id],
      note: page.dirty ? 'newer in memory' : waiting ? 'written, not synced' : 'saved',
    };
  });
}

// ---- Statements ----

function record(sql, result) {
  const entry = document.createElement('div');
  entry.className = 'entry';
  const code = document.createElement('pre');
  code.textContent = sql;
  entry.append(code);
  entry.insertAdjacentHTML('beforeend', drawResult(result));
  $('history').append(entry);
  $('history').scrollTop = $('history').scrollHeight;
}

// Runs statements until one fails. Returns what happened, or null if the power went out.
function execute(statements, survival) {
  const events = [];
  for (const sql of statements) {
    const result = machine.run(sql);
    record(sql, result);
    if (result.powerCut) {
      powerIsOut(result.log, survival);
      return null;
    }
    events.push(...result.events);
    if (result.error) break;
  }
  refresh();
  return events;
}

function runScript(script, cut) {
  const statements = machine.split(script);
  if (statements.error) {
    record(script, { error: statements.error });
    return;
  }
  checkAfter = null;
  machine.cutPowerAfter(cut ? 1 : 0);
  const events = execute(statements);
  if (!events) return;
  machine.cutPowerAfter(0);
  if (cut) {
    tell('The power stayed on', state.transaction
      ? 'Nothing was written to the disk yet, because the transaction is still open. Commit it to see a write.'
      : 'Those statements had nothing to write to the disk.');
  } else {
    describe(events);
  }
}

// Explains the most interesting thing that just happened.
function describe(events) {
  const last = (kind) => events.findLast((event) => event.kind === kind);
  const split = last('split');
  const merge = last('merge');
  if (split) {
    tell('A page was full', `Page ${split.page} had no room left, so half of it moved to the new page ${split.other}.`);
  } else if (merge) {
    tell('A page was too empty', `What was left in page ${merge.other} moved to page ${merge.page}, and page ${merge.other} is free again.`);
  } else if (last('checkpoint')) {
    tell('Checkpoint', 'All pages were written to the disk and synced. The log is no longer needed, so it starts over.');
  } else if (state.transaction) {
    tell('A transaction is open', 'Pull the plug now, and none of its changes may survive.');
  } else if (state.log.length) {
    tell('The database is running', 'Committed changes are in the log, but some pages on the disk are still old. Pull the plug: the log is enough to get everything back.');
  } else {
    tell('The database is running', 'Everything is on the disk. Change some rows to see the log fill up, or try one of the three crashes.');
  }
}

// ---- The power cut ----

function pull(survival) {
  machine.cutPower();
  powerIsOut(state.log, survival);
}

function powerIsOut(log, survival = pick(['none', 'all', 'random', 'random'])) {
  const disk = machine.restorePower(Math.floor(Math.random() * 2 ** 32), survival);
  const kept = disk.records;
  const lost = lostRecords(log, kept);
  const pages = pagesAfter(disk);
  const marks = new Map(lost.map(({ lsn }) => [lsn, 'lost']));
  const records = [...kept, ...lost.map((entry) => ({ ...entry, synced: false }))];

  document.body.dataset.power = 'off';
  enable(false);
  $('tabs').replaceChildren();
  $('tree').innerHTML = '<p class="gone">Memory is empty. Only the disk is left.</p>';
  showLog(records, marks);
  $('disk').innerHTML = drawDisk(pages);

  const torn = pages.filter((page) => page.status === 'torn').length;
  const damage = [
    lost.length && `${lost.length} log ${lost.length === 1 ? 'record is' : 'records are'} gone`,
    torn && `${torn} ${torn === 1 ? 'page is' : 'pages are'} half written`,
  ].filter(Boolean).join(' and ');
  tell('The power is out', damage ? `${damage}. This is all the database has to work with.`
    : 'The disk has no damage this time, but some of its pages may be out of date.');
  const start = button('Turn the power back on', () => recover({ kept, lost, records, marks, pages }));
  start.className = 'primary';
  $('story-actions').append(start);
  start.focus({ preventScroll: true });
  const { top, bottom } = start.getBoundingClientRect();
  const narrow = matchMedia('(max-width: 860px)').matches; // the log and the pages are further down
  if (narrow || top < 0 || bottom > innerHeight) $('story').scrollIntoView();
}

function pagesAfter(disk) {
  const use = uses();
  const sectors = new Map();
  for (const { file, sector, newest } of disk.leftovers) {
    if (file === 'data') sectors.set(sector, newest ? 'kept' : 'old');
  }
  const count = Math.max(disk.pages.length, state.pages.length);
  return Array.from({ length: count }, (_, id) => {
    const status = disk.pages[id] ?? 'empty';
    const own = Array.from({ length: 8 }, (_, i) => sectors.get(id * 8 + i) ?? 'safe');
    const note =
      status === 'torn' ? 'half old, half new'
      : status === 'empty' ? 'never written'
      : own.includes('kept') ? 'last write made it'
      : own.includes('old') ? 'last write is lost'
      : state.pages[id]?.dirty ? 'out of date'
      : 'saved';
    return { status, sectors: own, use: use[id] ?? 'new', note };
  });
}

// ---- The recovery ----

function recover({ kept, lost, records, marks, pages }) {
  const report = machine.start();
  const steps = recoverySteps(kept, lost, report);
  document.body.dataset.power = 'on';
  $('tree').innerHTML = '<p class="gone">The tree comes back when the pages are repaired.</p>';
  $('story').setAttribute('aria-live', 'off'); // too fast to be read out
  $('story-progress').hidden = false;
  $('story-progress').max = steps.length;

  let next = 0;
  const show = () => {
    const step = steps[next++];
    clearCurrent(marks);
    pages.forEach((page) => (page.status = page.status.replace(' current', '')));
    if (step.kind === 'redo' || step.kind === 'undo') {
      marks.set(step.lsn, `${step.kind === 'redo' ? 'redone' : 'undone'} current`);
      pages[step.page] = {
        ...pages[step.page],
        status: 'memory current',
        note: step.kind === 'redo' ? 'rebuilt in memory' : 'change taken back',
      };
    } else if (step.kind === 'write') {
      for (const page of pages) {
        if (page.status === 'memory') {
          Object.assign(page, { status: 'repaired', note: 'repaired', sectors: Array(8).fill('kept') });
        }
      }
    }
    tell('Recovering', step.text, true);
    showLog(records, marks);
    $('disk').innerHTML = drawDisk(pages);
    $('story-progress').value = next;
  };
  const finish = () => {
    clearTimeout(playing.timer);
    playing = null;
    $('story-progress').hidden = true;
    $('story').setAttribute('aria-live', 'polite');
    const focused = $('story-actions').contains(document.activeElement);
    state = undefined; // nothing to compare the tree with
    refresh();
    enable(true);
    if (checkAfter) execute([checkAfter]);
    tell('Recovered', summary(kept, lost, report) +
      (checkAfter ? ' The first query ran again to check it: compare the two results under SQL.' : ''));
    if (focused) $('story-title').focus({ preventScroll: true }); // its buttons are gone
    checkAfter = null;
  };
  const advance = () => (next < steps.length ? show() : finish());
  const pace = Math.max(80, Math.min(700, 6000 / steps.length));
  const tick = () => {
    advance();
    if (playing?.running) {
      playing.timer = setTimeout(tick, next <= 1 || next === steps.length ? 1500 : pace);
    }
  };

  const play = button('Pause', () => {
    playing.running = !playing.running;
    play.textContent = playing.running ? 'Pause' : 'Play';
    clearTimeout(playing.timer);
    if (playing.running) tick();
  });
  const step = button('Next step', () => {
    if (playing.running) play.click();
    advance();
  });
  $('story-actions').replaceChildren(play, step, button('Skip', finish));
  playing = { running: true, timer: 0 };
  if (matchMedia('(prefers-reduced-motion: reduce)').matches) {
    playing.running = false;
    play.textContent = 'Play';
    show();
  } else {
    tick();
  }
  step.focus({ preventScroll: true });
}

function clearCurrent(marks) {
  for (const [lsn, mark] of marks) marks.set(lsn, mark.replace(' current', ''));
}

// ---- Buttons ----

const experiments = {
  before() {
    checkAfter = TOTAL;
    if (execute([checkAfter, 'BEGIN', 'UPDATE accounts SET balance = balance + 1000'])) pull();
  },
  during() {
    const [from, to] = ids().slice(0, 2);
    checkAfter = `SELECT * FROM accounts WHERE id <= ${to}`;
    const ready = execute([
      checkAfter,
      'BEGIN',
      `UPDATE accounts SET balance = balance - 50 WHERE id = ${from}`,
      `UPDATE accounts SET balance = balance + 50 WHERE id = ${to}`,
    ]);
    if (!ready) return;
    machine.cutPowerAfter(1);
    execute(['COMMIT'], pick(['all', 'random']));
  },
  pages() {
    checkAfter = TOTAL;
    if (!execute(['UPDATE accounts SET balance = balance + 1', checkAfter])) return;
    const waiting = state.pages.filter((page) => page.dirty).length;
    machine.cutPowerAfter(Math.max(1, Math.ceil(waiting / 2)));
    execute(['CHECKPOINT'], 'random');
  },
};

const shortcuts = {
  add() {
    const used = new Set(ids());
    const rows = [];
    while (rows.length < 5) {
      const id = 1 + Math.floor(Math.random() * (used.size * 10 + 50));
      if (!used.has(id)) {
        used.add(id);
        rows.push(`(${id}, '${ownerName(id)}', 100)`);
      }
    }
    return `INSERT INTO accounts VALUES ${rows.join(', ')}`;
  },
  remove() {
    const all = ids();
    const first = Math.floor(Math.random() * Math.max(1, all.length - 4));
    const last = Math.min(first + 4, all.length - 1);
    return `DELETE FROM accounts WHERE id >= ${all[first] ?? 0} AND id <= ${all[last] ?? 0}`;
  },
  show: () => 'SELECT * FROM accounts',
  checkpoint: () => 'CHECKPOINT',
};

function ids() {
  return (machine.run('SELECT id FROM accounts').rows ?? []).map(([id]) => Number(id));
}

// The three crashes need their accounts and no open transaction.
function prepare() {
  if (state.transaction) execute(['ROLLBACK']);
  const table = machine.run('SELECT balance, owner FROM accounts LIMIT 1');
  if (table.error || ids().length < ACCOUNTS - 10) startOver();
  selected = 'accounts';
}

function startOver() {
  fillAccounts(machine);
  state = undefined;
  selected = 'accounts';
  $('history').replaceChildren();
  record(TOTAL, machine.run(TOTAL));
  refresh();
  describe([]);
}

function button(text, action) {
  const element = document.createElement('button');
  element.type = 'button';
  element.textContent = text;
  element.addEventListener('click', action);
  return element;
}

function enable(on) {
  for (const control of controls) control.disabled = !on;
}

function tell(title, text, keepActions = false) {
  $('story-title').textContent = title;
  $('story-text').textContent = text;
  if (!keepActions) $('story-actions').replaceChildren();
}

$('pull').addEventListener('click', () => {
  checkAfter = null;
  pull();
});
$('reset').addEventListener('click', startOver);
$('form').addEventListener('submit', (event) => {
  event.preventDefault();
  runScript($('sql').value, false);
});
$('run-cut').addEventListener('click', () => runScript($('sql').value, true));
$('sql').addEventListener('keydown', (event) => {
  if (event.key === 'Enter' && (event.ctrlKey || event.metaKey)) {
    event.preventDefault();
    $('form').requestSubmit();
  }
});
for (const element of document.querySelectorAll('[data-experiment]')) {
  element.addEventListener('click', () => {
    prepare();
    experiments[element.dataset.experiment]();
  });
}
for (const element of document.querySelectorAll('[data-shortcut]')) {
  element.addEventListener('click', () => runScript(shortcuts[element.dataset.shortcut](), false));
}

try {
  machine = await createMachine();
  startOver();
  enable(true);
} catch (error) {
  tell('The database did not start', `Reload the page to try again. The reason: ${error.message}`);
}
