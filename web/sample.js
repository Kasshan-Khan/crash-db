const FIRST = 'Amara Bruno Chloe Dario Elif Farid Greta Hugo Imani Jonas Kira Luca Mira Nils Omar Priya'.split(' ');
const LAST = 'Abernathy Bellweather Castellanos Dragomir Ellingsworth Featherstone Grunewald'.split(' ');

export const ownerName = (n) => `${FIRST[n % FIRST.length]} ${LAST[n % LAST.length]}`;

// The table takes more pages than fit in the cache. A transaction that changes every row therefore
// writes some of them before it commits, and a power cut leaves something to undo.
export const ACCOUNTS = 48;

export function fillAccounts(machine) {
  machine.reset();
  machine.run('CREATE TABLE accounts (id INT PRIMARY KEY, owner TEXT, balance INT)');
  for (let i = 1; i <= ACCOUNTS; i++) {
    machine.run(`INSERT INTO accounts VALUES (${i * 10}, '${ownerName(i)}', 100)`);
  }
  machine.run('CHECKPOINT');
}
