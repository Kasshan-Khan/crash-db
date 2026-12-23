// Draws the tree, the log and the disk. Nothing here changes the database.

const escape = (text) =>
  String(text).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' })[c]);

const LEAF_WIDTH = 116;
const GAP = 14;
const LEVEL = 58;
const COLUMNS = 4;
const SHOWN = 16;

function size(node) {
  if (!node.leaf) return { width: Math.max(LEAF_WIDTH, node.keys.length * 34 + 20), height: 50 };
  const rows = Math.max(1, Math.ceil(Math.min(node.keys.length, SHOWN) / COLUMNS));
  return { width: LEAF_WIDTH, height: 34 + rows * 16 };
}

// Leaves go side by side, and every parent is centred above its children.
function layout(nodes) {
  const byPage = new Map(nodes.map((node) => [node.page, { ...node, ...size(node) }]));
  const heights = [];
  for (const node of byPage.values()) {
    heights[node.depth] = Math.max(heights[node.depth] ?? 0, node.height);
  }
  const tops = [];
  heights.reduce((top, height, depth) => ((tops[depth] = top), top + height + LEVEL), 0);
  let right = 0;
  const place = (page) => {
    const node = byPage.get(page);
    node.y = tops[node.depth];
    if (node.leaf) {
      node.x = right;
      right += node.width + GAP;
      return node;
    }
    const children = node.children.map(place);
    const first = children[0];
    const last = children[children.length - 1];
    node.x = (first.x + last.x + last.width - node.width) / 2;
    return node;
  };
  place(nodes[0].page);
  const all = [...byPage.values()];
  const left = Math.min(...all.map((node) => node.x));
  return {
    nodes: byPage,
    left,
    width: Math.max(...all.map((node) => node.x + node.width)) - left,
    height: Math.max(...all.map((node) => node.y + node.height)),
  };
}

export function drawTree(table, pages, before) {
  const { nodes, left, width, height } = layout(table.nodes);
  const oldKeys = new Map((before?.nodes ?? []).map((node) => [node.page, new Set(node.keys)]));
  const knownKeys = new Set((before?.nodes ?? []).flatMap((node) => (node.leaf ? node.keys : [])));
  let edges = '';
  let boxes = '';
  for (const node of nodes.values()) {
    node.children.forEach((page, i) => {
      const child = nodes.get(page);
      const x = node.x + ((i + 0.5) * node.width) / node.children.length;
      const y = node.y + node.height;
      const toX = child.x + child.width / 2;
      const middle = (y + child.y) / 2;
      edges += `<path d="M${x} ${y}C${x} ${middle} ${toX} ${middle} ${toX} ${child.y}"/>`;
    });
    const isNew = before && !oldKeys.has(node.page);
    const status = pages[node.page]?.dirty ? 'memory' : 'safe';
    let keys = '';
    node.keys.slice(0, node.leaf ? SHOWN : undefined).forEach((key, i) => {
      const x = node.leaf ? 18 + (i % COLUMNS) * 26 : 27 + i * 34;
      const y = node.leaf ? 40 + Math.floor(i / COLUMNS) * 16 : 40;
      const added = before && node.leaf && !knownKeys.has(key);
      keys += `<text class="key${added ? ' added' : ''}" x="${x}" y="${y}">${escape(key)}</text>`;
    });
    const more = node.leaf && node.keys.length > SHOWN ? `, ${node.keys.length - SHOWN} more not shown` : '';
    boxes += `<g class="node ${status}${isNew ? ' fresh' : ''}" transform="translate(${node.x} ${node.y})">
      <title>Page ${node.page}: ${node.keys.length} keys${more}, ${node.used}% full, ${
        status === 'memory' ? 'newer in memory than on the disk' : 'same on the disk'
      }</title>
      <rect class="box" width="${node.width}" height="${node.height}" rx="5"/>
      <rect class="fill" y="21" width="${(node.width * node.used) / 100}" height="3"/>
      <text class="page" x="9" y="15">page ${node.page}</text>
      <text class="used" x="${node.width - 9}" y="15">${node.used}%</text>${keys}</g>`;
  }
  const label = `B+ tree of ${table.name} with ${nodes.size} ${nodes.size === 1 ? 'page' : 'pages'}`;
  return `<svg role="img" aria-label="${escape(label)}" width="${width + 4}" height="${height + 4}"
    viewBox="${left - 2} -2 ${width + 4} ${height + 4}"><g class="edges">${edges}</g>${boxes}</svg>`;
}

const RECORD_TEXT = {
  begin: (r) => `Transaction ${r.txn} starts`,
  change: (r) => `Transaction ${r.txn} changes page ${r.page}${r.copy ? ', with a full copy of the page' : ''}`,
  undo: (r) => `Transaction ${r.txn} takes back a change to page ${r.page}`,
  commit: (r) => `Transaction ${r.txn} commits`,
  rollback: (r) => `Transaction ${r.txn} is rolled back`,
};

// `marks` maps record positions to extra classes.
export function drawLog(records, marks = new Map()) {
  const groups = [];
  for (const record of records) {
    if (groups.at(-1)?.txn !== record.txn) groups.push({ txn: record.txn, records: [] });
    groups.at(-1).records.push(record);
  }
  return groups
    .map(({ txn, records: own }) => {
      const blocks = own.map((record) => {
        const symbol = { begin: '', change: record.page, undo: record.page, commit: '✓', rollback: '✕' };
        const where = marks.get(record.lsn)?.includes('lost')
          ? 'lost'
          : record.synced ? 'on the disk' : 'only in memory';
        const text = `${RECORD_TEXT[record.type](record)}. ${record.bytes} bytes, ${where}.`;
        return `<li class="record ${record.type} ${record.synced ? 'safe' : 'memory'} ${
          record.copy ? 'copy' : ''} ${marks.get(record.lsn) ?? ''}" title="${escape(text)}"
          ><span aria-hidden="true">${symbol[record.type]}</span><span class="hidden">${escape(text)}</span></li>`;
      });
      return `<li class="txn"><span class="txn-name">Transaction ${txn}</span><ol>${blocks.join('')}</ol></li>`;
    })
    .join('');
}

// Each page has a status, its eight sectors and what it is used for.
export function drawDisk(pages) {
  return pages
    .map(({ status, sectors, use, note }, id) => {
      const strip = sectors.map((sector) => `<i class="${sector}"></i>`).join('');
      return `<li class="tile ${status}"><b>${id}</b><span class="use">${escape(use)}</span>
        <span class="sectors" aria-hidden="true">${strip}</span><span class="note">${escape(note)}</span></li>`;
    })
    .join('');
}

export function drawResult(result) {
  if (result.powerCut) return '<p class="error">The power went out before this finished.</p>';
  if (result.error) return `<p class="error">${escape(result.error)}</p>`;
  const shown = result.rows.slice(0, 8);
  const row = (cells, tag) =>
    `<tr>${cells.map((cell) => `<${tag}>${escape(cell ?? 'NULL')}</${tag}>`).join('')}</tr>`;
  const table = result.columns.length
    ? `<div class="scroll"><table><thead>${row(result.columns, 'th')}</thead><tbody>${shown
        .map((cells) => row(cells, 'td'))
        .join('')}</tbody></table></div>`
    : '';
  const hidden = result.rows.length - shown.length;
  return `${table}<p class="message">${escape(result.message)}${
    hidden > 0 ? `. ${hidden} more not shown` : ''}</p>`;
}
