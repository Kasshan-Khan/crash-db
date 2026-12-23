// Which of the last writes make it to the disk, in the order of `Survival` in src/disk.h.
const SURVIVAL = { random: 0, none: 1, all: 2 };

// The database, its memory and its disk, as compiled from tools/web.cpp.
export async function createMachine() {
  // Imported here and not at the top, so that the page can tell if it fails to load.
  const { default: createEngine } = await import('./engine/engine.mjs');
  const engine = await createEngine();
  const call = (name, types = [], values = []) =>
    JSON.parse(engine.ccall(`machine_${name}`, 'string', types, values));
  const order = (name, types = [], values = []) =>
    engine.ccall(`machine_${name}`, null, types, values);

  order('new');
  return {
    reset: () => order('new'),
    run: (sql) => call('run', ['string'], [sql]),
    state: () => call('state'),
    split: (script) => call('split', ['string'], [script]),
    cutPower: () => order('cut_power'),
    // The n-th write or sync from now will not finish. 0 cancels.
    cutPowerAfter: (n) => order('cut_power_after', ['number'], [n]),
    // Turns the power back on and tells what the disk kept. start() then repairs the database.
    restorePower: (seed, survival) =>
      call('restore_power', ['number', 'number'], [seed, SURVIVAL[survival]]),
    start: () => call('start'),
  };
}
