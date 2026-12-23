// Runs the compiled engine through the same calls as the page: node tests/web_test.mjs
import assert from 'node:assert/strict';
import { createMachine } from '../web/machine.js';
import { lostRecords, recoverySteps, summary } from '../web/recovery.js';
import { ACCOUNTS, fillAccounts } from '../web/sample.js';
import { drawDisk, drawLog, drawResult, drawTree } from '../web/view.js';

const machine = await createMachine();
const TOTAL = 'SELECT COUNT(*), SUM(balance) FROM accounts';
const survivals = ['random', 'none', 'all'];

function crash(seed, log) {
  const disk = machine.restorePower(seed, survivals[seed % 3]);
  const lost = lostRecords(log, disk.records);
  const report = machine.start();
  assert.equal(report.records, disk.records.length);
  const steps = recoverySteps(disk.records, lost, report);
  assert.equal(steps.filter((step) => step.kind === 'redo').length, report.redone);
  assert.equal(steps.filter((step) => step.kind === 'undo').length, report.undone);
  assert.ok(summary(disk.records, lost, report));
  return { disk, lost, report };
}

const seen = { undone: 0, kept: 0, lost: 0, torn: 0 };
for (let seed = 0; seed < 150; seed++) {
  // An open transaction disappears completely.
  fillAccounts(machine);
  machine.run('BEGIN');
  machine.run('UPDATE accounts SET balance = balance + 1000');
  let { log } = machine.state();
  machine.cutPower();
  const open = crash(seed, log);
  seen.undone += open.report.undone > 0;
  assert.deepEqual(machine.run(TOTAL).rows, [[`${ACCOUNTS}`, `${ACCOUNTS * 100}`]]);

  // A commit happens completely or not at all.
  machine.run('BEGIN');
  machine.run('UPDATE accounts SET balance = balance - 50 WHERE id = 10');
  machine.run('UPDATE accounts SET balance = balance + 50 WHERE id = 20');
  machine.cutPowerAfter(1 + (seed % 2));
  const commit = machine.run('COMMIT');
  assert.equal(commit.powerCut, true);
  crash(seed, commit.log);
  const pair = machine.run('SELECT balance FROM accounts WHERE id <= 20').rows.flat().join();
  assert.ok(pair === '100,100' || pair === '50,150', pair);
  seen[pair === '50,150' ? 'kept' : 'lost']++;

  // Half-written pages are repaired.
  assert.equal(machine.run('UPDATE accounts SET balance = 7').error, undefined);
  ({ log } = machine.state());
  machine.cutPowerAfter(3);
  assert.equal(machine.run('CHECKPOINT').powerCut, true);
  seen.torn += crash(seed, log).disk.pages.includes('torn');
  assert.deepEqual(machine.run(TOTAL).rows, [[`${ACCOUNTS}`, `${ACCOUNTS * 7}`]]);
}
for (const [outcome, times] of Object.entries(seen)) {
  assert.ok(times > 0, `${outcome} never happened`);
}

// Looking at the database changes nothing.
fillAccounts(machine);
machine.run('BEGIN');
machine.run('UPDATE accounts SET balance = 1');
assert.deepEqual(machine.state(), machine.state());

// Everything can be drawn, and text from the database cannot become markup.
const state = machine.state();
assert.equal(state.transaction, true);
assert.match(drawTree(state.tables[0], state.pages), /^<svg/);
assert.equal(drawLog(state.log).match(/class="record /g).length, state.log.length);
assert.equal(drawDisk([{ status: 'safe', sectors: ['safe'], use: '<b>', note: '' }]).includes('<b><'), false);
machine.run(`INSERT INTO accounts VALUES (1, '<img src=x> "\\ äöü', 9223372036854775807)`);
const row = machine.run('SELECT owner, balance FROM accounts WHERE id = 1');
assert.deepEqual(row.rows, [['<img src=x> "\\ äöü', '9223372036854775807']]);
assert.equal(drawResult(row).includes('<img'), false);
assert.match(machine.run('SELECT').error, /^expected/);
assert.deepEqual(machine.split("SELECT ';'; BEGIN"), ["SELECT ';'", 'BEGIN']);
console.log('ok', seen);
