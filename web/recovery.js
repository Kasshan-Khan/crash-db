// Turns what the engine reports about a crash into steps that can be shown one by one.

const count = (n, one, many = `${one}s`) => `${n} ${n === 1 ? one : many}`;

// `before` is the log as the database knew it, `kept` what the disk has of it.
export function lostRecords(before, kept) {
  const survived = new Set(kept.map((record) => record.lsn));
  const last = kept.length ? kept[kept.length - 1].lsn : 0;
  return before.filter((record) => !survived.has(record.lsn) && record.lsn > last);
}

export function recoverySteps(kept, lost, report) {
  const records = new Map(kept.map((record) => [record.lsn, record]));
  const steps = [];
  if (kept.length === 0) {
    steps.push({ kind: 'read', text: 'Read the log. It is empty, so there is nothing to repair.' });
    return steps;
  }
  steps.push({
    kind: 'read',
    text:
      `Read the log. ${count(kept.length, 'record')} can be used` +
      (lost.length ? `, ${count(lost.length, 'record')} never made it to the disk.` : '.'),
  });
  for (const event of report.events) {
    const record = records.get(event.lsn);
    if (event.kind === 'redo') {
      steps.push({
        kind: 'redo',
        lsn: event.lsn,
        page: event.page,
        text: record?.copy
          ? `Redo: rebuild page ${event.page} from the full copy in the log, then apply the change.`
          : `Redo: apply the next change to page ${event.page}.`,
      });
    } else if (event.kind === 'undo') {
      steps.push({
        kind: 'undo',
        lsn: event.lsn,
        page: event.page,
        text: `Undo: transaction ${report.unfinished} never committed, so its change to page ${event.page} is taken back.`,
      });
    }
  }
  steps.push({
    kind: 'write',
    text: 'Write the repaired pages to the disk, sync them, and start a new log.',
  });
  return steps;
}

export function summary(kept, lost, report) {
  if (report.unfinished) {
    return (
      `Transaction ${report.unfinished} had not committed when the power went out, so ` +
      `${report.undone === 1 ? 'its change was' : `all ${report.undone} of its changes were`} taken back.`
    );
  }
  const interrupted = lost.length ? lost[lost.length - 1].txn : 0;
  if (interrupted) {
    return `Transaction ${interrupted} never fully reached the log, so it is as if it had never run.`;
  }
  const last = kept[kept.length - 1];
  if (last?.type === 'commit') {
    return `Transaction ${last.txn} had reached the log before the power went out, so all of it is there.`;
  }
  return 'Everything that was committed is there.';
}
