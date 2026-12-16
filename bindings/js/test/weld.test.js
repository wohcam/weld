'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const test = require('node:test');

const weld = require('..');

function sample(size, seed) {
  let state = seed >>> 0;
  const out = Buffer.alloc(size);
  for (let i = 0; i < size; ++i) {
    state = (Math.imul(state, 1103515245) + 12345) >>> 0;
    out[i] = (state >>> 16) % 64;
  }
  return out;
}

function edited(data, seed) {
  let state = seed >>> 0;
  let out = Buffer.from(data);
  for (let i = 0; i < 20; ++i) {
    state = (Math.imul(state, 1103515245) + 12345) >>> 0;
    const at = (state >>> 4) % out.length;
    const run = Buffer.alloc(1 + (state % 30), state >>> 8);
    out = Buffer.concat([out.subarray(0, at), run, out.subarray(at + 1)]);
  }
  return out;
}

const oldData = sample(400000, 1);
const newData = edited(oldData, 2);

test('round trip', () => {
  const patch = weld.diff(oldData, newData);
  assert.ok(patch.length < newData.length / 10);
  assert.deepEqual(weld.apply(oldData, patch), newData);
  const info = weld.inspect(patch);
  assert.equal(info.oldSize, oldData.length);
  assert.equal(info.newSize, newData.length);
  assert.equal(weld.verify(patch).newSize, newData.length);
  assert.deepEqual(weld.diff(new Uint8Array(oldData), newData, { threads: 1 }), patch);
  assert.ok(weld.version().length > 0);
});

test('errors', () => {
  assert.throws(() => weld.inspect(Buffer.from('not a patch at all')),
    (error) => error.weldCode === weld.ErrorCode.INVALID_PATCH);
  const patch = weld.diff(oldData, newData);
  const wrong = Buffer.from(oldData);
  wrong[13] ^= 1;
  assert.throws(() => weld.apply(wrong, patch), (error) => error.weldCode === weld.ErrorCode.OLD_MISMATCH);
  const limited = { memoryLimit: newData.length - 1 };
  assert.throws(() => weld.apply(oldData, patch, limited), (error) => error.weldCode === weld.ErrorCode.LIMITS);
  assert.deepEqual(weld.apply(oldData, patch, { memoryLimit: -1 }), newData);
  assert.deepEqual(weld.apply(oldData, patch, { memoryLimit: NaN }), newData);
  assert.throws(() => weld.diff(oldData), TypeError);
});

test('an asynchronous apply over the limit is rejected', async () => {
  const patch = weld.diff(oldData, newData);
  await assert.rejects(weld.applyAsync(oldData, patch, { memoryLimit: newData.length - 1 }),
    (error) => error.weldCode === weld.ErrorCode.LIMITS);
});

test('asynchronous calls report progress and stop when cancelled', async () => {
  const seen = [];
  const patch = await weld.diffAsync(oldData, newData, { progress: (p) => seen.push(p) });
  assert.deepEqual(await weld.applyAsync(oldData, patch, { threads: 2 }), newData);
  for (let i = 0; i < 100 && seen.at(-1)?.phase !== weld.Phase.CHECK; ++i) {
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
  assert.equal(seen[0].phase, weld.Phase.SEARCH);
  assert.equal(seen.at(-1).phase, weld.Phase.CHECK);
  const cancel = new weld.Cancel();
  cancel.request();
  await assert.rejects(weld.diffAsync(oldData, newData, { cancel }),
    (error) => error.weldCode === weld.ErrorCode.CANCELLED);
  await assert.rejects(weld.applyAsync(oldData, patch, { cancel }),
    (error) => error.weldCode === weld.ErrorCode.CANCELLED);
});

test('files and trees', () => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'weld-js-'));
  try {
    const at = (...parts) => path.join(root, ...parts);
    const write = (file, data) => {
      fs.mkdirSync(path.dirname(file), { recursive: true });
      fs.writeFileSync(file, data);
    };
    const old = sample(100000, 3);
    const next = edited(old, 4);
    write(at('old'), old);
    write(at('new'), next);
    weld.diffFile(at('old'), at('new'), at('patch'));
    assert.throws(() => weld.diffFile(at('old'), at('new'), at('patch')),
      (error) => error.weldCode === weld.ErrorCode.EXISTS);
    assert.equal(weld.inspectFile(at('patch')).newSize, next.length);
    weld.verifyFile(at('patch'), at('old'));
    weld.applyFile(at('old'), at('patch'), at('rebuilt'));
    assert.deepEqual(fs.readFileSync(at('rebuilt')), next);
    weld.applyInPlace(at('old'), at('patch'));
    assert.deepEqual(fs.readFileSync(at('old')), next);

    const a = sample(50000, 5);
    const b = sample(30000, 6);
    for (const tree of ['old-tree', 'work']) {
      write(at(tree, 'a.bin'), a);
      write(at(tree, 'sub', 'b.bin'), b);
    }
    write(at('new-tree', 'a.bin'), edited(a, 7));
    write(at('new-tree', 'moved', 'b.bin'), b);
    weld.diffTree(at('old-tree'), at('new-tree'), at('tree.weld'));
    const info = weld.inspectTree(at('tree.weld'));
    assert.equal(info.files, 2);
    assert.equal(info.copied, 1);
    weld.verifyTree(at('tree.weld'), at('work'));
    weld.applyTree(at('work'), at('tree.weld'), { backup: true });
    assert.deepEqual(fs.readFileSync(at('work', 'moved', 'b.bin')), b);
    weld.rollbackTree(at('work'));
    assert.deepEqual(fs.readFileSync(at('work', 'sub', 'b.bin')), b);
  } finally {
    fs.rmSync(root, { recursive: true, force: true });
  }
});
