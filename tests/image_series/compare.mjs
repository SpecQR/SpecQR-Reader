// Optional replay of the synthetic accuracy comparison. No package installation.
// Keep the grid stream in memory and validate it before invoking either probe.
import {execFileSync} from 'node:child_process';
import {createHash} from 'node:crypto';
import {resolve} from 'node:path';
import {pathToFileURL} from 'node:url';

const [generator, ...probes] = process.argv.slice(2);
if (probes.length !== 1 && probes.length !== 2) {
  throw new Error('Usage: node compare.mjs SPECQR_DIRECTORY [BASELINE_PROBE] CANDIDATE_PROBE');
}
const {generate} = await import(pathToFileURL(resolve(generator, 'src/index.js')));
const pieces = [];
const ids = [];
for (let version = 1; version <= 40; version++) {
  const n = 17 + 4 * version;
  const length = Math.max(4, Math.floor(n * n / 40) - 7);
  for (const ec of 'LMQH') {
    for (let mask = 0; mask < 8; mask++) {
      const code = ec.charCodeAt(0);
      const payload = Uint8Array.from({length}, (_, i) => (version * 157 + i * 41 + mask * 197 + code) & 255);
      const matrix = generate(payload, {
        output: 'matrix', version, maskPattern: mask, errorCorrectionLevel: ec, boostErrorCorrection: false
      });
      pieces.push(Buffer.from([version, code, mask, length & 255, length >> 8]),
        payload, Buffer.from(matrix.flat().map(Number)));
      const id = 'v' + version + ec + 'm' + mask;
      ids.push('clean/' + id);
      if (mask % 4 === 0) ids.push('distorted/' + id);
    }
  }
}
const input = Buffer.concat(pieces);
const sha256 = createHash('sha256').update(input).digest('hex');
if (sha256 !== '6064a20f1897a61493f6e3034f59fa7d2b83f7a0fa1a0e31875fa1d467fb42ce') {
  throw new Error('Unexpected grids or payloads. Check the SpecQR revision.');
}

function run(executable) {
  const output = execFileSync(resolve(executable), [], {input, encoding: 'utf8'});
  const lines = output.trimEnd().split(/\r?\n/);
  if (lines.length !== 1600) throw new Error('Incomplete or duplicate image results');
  return lines.map((line, i) => {
    const [id, status, limit, ...extra] = line.split(' ');
    if (id !== ids[i] || !['none', 'resource_limit', 'not_found'].includes(status) ||
        !['0', '1'].includes(limit) || extra.length) {
      throw new Error('Invalid probe response for ' + ids[i]);
    }
    return {id, status, limited: limit === '1'};
  });
}

// One probe checks the previously recovered set in CI. With two probes,
// compare actual per-image results, including losses masked by other gains.
const before = probes.length === 2 ? run(probes[0]) : null;
const after = run(probes[probes.length - 1]);
const report = {sha256};
for (const name of ['clean', 'distorted']) {
  const group = {total: 0, exact: 0, limitedExact: 0, missed: []};
  if (before) Object.assign(group, {baselineExact: 0, gained: [], lost: []});
  for (const [i, row] of after.entries()) {
    const {id, status, limited} = row;
    if (!id.startsWith(name + '/')) continue;
    const current = status === 'none';
    group.total++;
    if (current) group.exact++;
    if (current && limited) group.limitedExact++;
    if (!current) group.missed.push(row);
    if (before) {
      const previous = before[i].status === 'none';
      if (previous) group.baselineExact++;
      if (!previous && current) group.gained.push(id);
      if (previous && !current) group.lost.push(id);
    }
  }
  report[name] = group;
  // The original projection cuts off a data module in this one image.
  // A wrong symbol is always a hard error in the probe, even here.
  const regression = before ? group.lost.length > 0 :
    group.missed.some(row => row.id !== 'distorted/v36Lm0');
  if (regression || !group.exact) process.exitCode = 1;
}
console.log(JSON.stringify(report, null, 2));
