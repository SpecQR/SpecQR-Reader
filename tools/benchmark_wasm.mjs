// Optional Node companion to benchmark_reader.py. Use the same direct ABI
// adapter as the browser parity tests. Neither the Worker nor file I/O is timed.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {pathToFileURL} from 'node:url';
import {invoke} from '../browser/trial/tests/wasm-api.mjs';

const [baseline, candidate, count] = process.argv.slice(2);
const rounds = Number(count);
assert(Number.isSafeInteger(rounds) && rounds > 0);
const input = readFileSync(0);
const end = input.indexOf(10);
assert(end > 0);
const [width, height, channels, invert] = input.subarray(0, end).toString('ascii').split(' ').map(Number);
const pixels = input.subarray(end + 1);
const stride = width * Math.max(1, channels);
assert([0, 1, 3].includes(channels) && [0, 1].includes(invert));
assert.equal(pixels.length, stride * height);
const spec = {kind: channels ? 'image' : 'grid', width, height, stride, channels: channels || 1, flags: 2 * invert};

function check(reply, expected) {
  assert.equal(reply.liveInputBytes, 0);
  assert.equal(reply.resultBytes, 0);
  if (expected) assert.deepEqual(reply.result, expected);
}

async function prepare(file) {
  const factory = (await import(pathToFileURL(file))).default;
  const module = await factory();
  const trace = invoke(module, {...spec, flags: spec.flags | 1}, pixels);
  check(trace);
  const result = trace.result;
  const plain = {...result, trace: [], symbols: result.symbols.map(s => ({...s, trace: []}))};
  for (let i = 0; i < 3; i++) check(invoke(module, spec, pixels), plain);
  const observations = {result, samples_ms: [], heap_bytes: module.HEAPU8.byteLength};
  return {module, observations, plain};
}

const sides = [await prepare(baseline), await prepare(candidate)];
for (let r = 0; r < rounds; r++) {
  for (const i of (r % 2 === 0 ? [0, 1] : [1, 0])) {
    const {module, observations, plain} = sides[i];
    const start = process.hrtime.bigint();
    const reply = invoke(module, spec, pixels);
    const elapsed = Number(process.hrtime.bigint() - start) / 1e6;
    check(reply, plain);
    observations.samples_ms.push(elapsed);
    observations.heap_bytes = Math.max(observations.heap_bytes, reply.heapBytes);
  }
}
process.stdout.write(JSON.stringify(sides.map(s => s.observations)));
