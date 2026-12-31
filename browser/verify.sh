#!/bin/bash
# Build the same bridge for native and Wasm, using only the pinned local SDK.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${EMXX:?Set EMXX to the absolute path of the pinned em++ compiler}"
out=browser/build
reports="$out/evidence"
tests=browser/trial/tests
mkdir -p "$reports"

make -j2 all
bash browser/build.sh native "$out"
bash browser/build.sh wasm browser/trial/assets
node "$tests/run-parity.mjs" "$PWD/$out/native-bridge" "$reports/wasm"
node "$tests/compare-cli.mjs" "$PWD/build/specqr-reader" \
  "$reports/wasm/native-observed.json" "$reports/cli-comparison.json"
node "$tests/test-harness-controls.mjs" "$reports/harness-controls.json"

# Fault injection is linked only into these two dedicated test binaries.
bash browser/build.sh contract "$out"
bash browser/build.sh wasm-contract "$out"
"$out/bridge-contract" fixtures/grids/segno-v01-H-m0.grid > "$reports/native.ndjson"
node "$out/wasm-contract.cjs" /fixture.grid > "$reports/wasm.ndjson"
node --input-type=module - "$reports/native.ndjson" "$reports/wasm.ndjson" <<'JS'
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
for (const file of process.argv.slice(2)) {
  const responses = readFileSync(file, 'utf8').trimEnd().split(/\r?\n/).map(line => JSON.parse(line));
  assert.equal(responses.length, 512);
  for (const response of responses) {
    assert.equal(response.ok, response.error === 'none');
    assert.equal(response.work_limit_reached, false);
    if (response.ok) {
      assert.equal(response.symbols.length, 1);
      assert.equal(response.symbols[0].bytes_hex, 'c879d793d7');
      assert.equal(response.symbols[0].noncanonical_padding, true);
    } else {
      assert.equal(response.error, 'resource_limit');
      assert.deepEqual(response.symbols, []);
    }
  }
  assert(responses.some(r => r.ok) && responses.some(r => !r.ok));
}
JS
