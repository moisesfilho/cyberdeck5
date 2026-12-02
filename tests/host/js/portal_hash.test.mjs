/**
 * Focused host tests for the browser hash/upload helper.
 *
 * Deterministic and offline: no network, no real browser, no 4 GiB allocation
 * and no device. Run with the ephemeral pinned Node runtime:
 *
 *   PORTAL_NODE=/tmp/opencode/portal-node/bin/node \
 *     /tmp/opencode/portal-node/bin/node --test tests/host/js/
 *
 * The fake File implements only what the helper is allowed to use: numeric
 * `size`, `slice(start,end)` and `arrayBuffer()`; asking for more than one
 * chunk or for the whole file fails, proving O(chunk) reads.
 */

import assert from 'node:assert/strict';
import test from 'node:test';
import { spawnSync } from 'node:child_process';
import { readFile } from 'node:fs/promises';

import {
  MAX_UPLOAD_BYTES,
  sha256_hex_of_file,
  validate_file_size,
} from '../../../web/portal/portal_hash.mjs';
import { EXPECTED_HASH_HEADER, upload_file } from '../../../web/portal/portal_upload.mjs';
import { sha256 } from '../../../web/portal/vendor/noble-hashes/sha2.js';

const HEX64 = /^[0-9a-f]{64}$/;
const EMPTY_SHA256 = 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855';
const ABC_SHA256 = 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad';
const NIST_56 = 'abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq';
const NIST_56_SHA256 = '248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1';

function bytes_of(text) {
  return new TextEncoder().encode(text);
}

function pattern_bytes(length, seed = 0) {
  const bytes = new Uint8Array(length);
  for (let index = 0; index < length; index += 1) bytes[index] = (index * 31 + 7 + seed) & 0xff;
  return bytes;
}

/** Fake File: deterministic bytes, bounded slices, instruments every read. */
class FakeFile {
  constructor(size, { seed = 0, maxSlice = Infinity, shortRead = false } = {}) {
    this.size = size;
    this.seed = seed;
    this.maxSlice = maxSlice;
    this.shortRead = shortRead;
    this.slices = [];
  }

  slice(start, end) {
    assert.ok(Number.isSafeInteger(start) && Number.isSafeInteger(end), 'safe slice bounds');
    assert.ok(start >= 0 && end <= this.size && start <= end, 'slice inside file');
    assert.ok(end - start <= this.maxSlice, 'slice must never exceed one chunk');
    this.slices.push([start, end]);
    const self = this;
    return {
      async arrayBuffer() {
        const length = end - start;
        const bytes = new Uint8Array(length);
        for (let index = 0; index < length; index += 1) bytes[index] = (start + index) * 31 + 7 + self.seed;
        for (let index = 0; index < bytes.length; index += 1) bytes[index] &= 0xff;
        if (self.shortRead && length > 0) return bytes.slice(0, length - 1).buffer;
        return bytes.buffer;
      },
    };
  }
}

const no_yield = async () => {};

test('known SHA-256 vectors, including the empty body', async () => {
  assert.equal(await sha256_hex_of_file(new File([], 'empty.bin'), { yieldFn: no_yield }), EMPTY_SHA256);
  assert.equal(
    await sha256_hex_of_file(new File([bytes_of('abc')], 'abc.bin'), { yieldFn: no_yield }),
    ABC_SHA256,
  );
  assert.equal(
    await sha256_hex_of_file(new File([bytes_of(NIST_56)], 'nist.bin'), { yieldFn: no_yield }),
    NIST_56_SHA256,
  );
  /* The same body read one byte at a time must produce the same digest. */
  assert.equal(
    await sha256_hex_of_file(new File([bytes_of('abc')], 'abc.bin'), { chunkBytes: 1, yieldFn: no_yield }),
    ABC_SHA256,
  );
  for (const hex of [EMPTY_SHA256, ABC_SHA256, NIST_56_SHA256]) assert.match(hex, HEX64);
});

test('chunk boundaries and bounded reads', async () => {
  const chunk = 4;
  for (const size of [0, 1, 3, 4, 5, 13]) {
    const file = new FakeFile(size, { maxSlice: chunk });
    const digest = await sha256_hex_of_file(file, { chunkBytes: chunk, yieldFn: no_yield });
    assert.match(digest, HEX64);
    /* Independent oracle: one-shot hash of the same bytes. */
    assert.equal(digest, Buffer.from(sha256(pattern_bytes(size))).toString('hex'));
    const expected_slices = size === 0 ? 0 : Math.ceil(size / chunk);
    assert.equal(file.slices.length, expected_slices, `slice count for size ${size}`);
    for (const [start, end] of file.slices) {
      assert.ok(end > start, 'no empty slice');
      assert.ok(end - start <= chunk, 'never reads beyond one chunk');
      assert.ok(end <= size, 'never reads past EOF');
    }
  }
});

test('same length with one altered byte produces a different digest', async () => {
  const size = 64;
  const original = new FakeFile(size, { seed: 0 });
  const altered = new FakeFile(size, { seed: 1 });
  assert.equal(original.size, altered.size);
  const first = await sha256_hex_of_file(original, { chunkBytes: 8, yieldFn: no_yield });
  const second = await sha256_hex_of_file(altered, { chunkBytes: 8, yieldFn: no_yield });
  assert.notEqual(first, second);
  assert.equal(first, Buffer.from(sha256(pattern_bytes(size, 0))).toString('hex'));
  assert.equal(second, Buffer.from(sha256(pattern_bytes(size, 1))).toString('hex'));
});

test('size domain: safe integers 0..0xFFFFFFFF accepted, above rejected before reading', async () => {
  assert.equal(validate_file_size(0), 0);
  assert.equal(validate_file_size(0x80000000), 0x80000000);
  assert.equal(validate_file_size(MAX_UPLOAD_BYTES), MAX_UPLOAD_BYTES);
  for (const bad of [MAX_UPLOAD_BYTES + 1, Number.MAX_SAFE_INTEGER + 1, NaN, 1.5, -1, '4']) {
    assert.throws(() => validate_file_size(bad), RangeError);
  }
  const oversized = new FakeFile(MAX_UPLOAD_BYTES + 1, { maxSlice: 1024 });
  await assert.rejects(sha256_hex_of_file(oversized, { chunkBytes: 1024, yieldFn: no_yield }), RangeError);
  assert.equal(oversized.slices.length, 0, 'oversized file must not be read');
});

test('does not require Web Crypto (LAN HTTP insecure context)', () => {
  /* Run the helper in a child process with the global Web Crypto disabled. */
  const script = `
    Object.defineProperty(globalThis, 'crypto', { value: undefined, configurable: true });
    const { sha256_hex_of_file } = await import(${JSON.stringify(new URL('../../../web/portal/portal_hash.mjs', import.meta.url).href)});
    const hasher = await sha256_hex_of_file(new File([new TextEncoder().encode('abc')], 'abc.bin'), {
      yieldFn: async () => {},
    });
    console.log(hasher);
  `;
  const child = spawnSync(process.execPath, ['--input-type=module', '-e', script], { encoding: 'utf8' });
  assert.equal(child.status, 0, child.stderr);
  assert.equal(child.stdout.trim(), ABC_SHA256);
});

test('cancellation stops the pre-hash and never starts a POST', async () => {
  const controller = new AbortController();
  const file = new FakeFile(64, { maxSlice: 8 });
  await assert.rejects(
    sha256_hex_of_file(file, {
      chunkBytes: 8,
      signal: controller.signal,
      onProgress: (done) => {
        if (done >= 8) controller.abort();
      },
      yieldFn: no_yield,
    }),
    (error) => error.name === 'AbortError',
  );
  assert.equal(file.slices.length, 1, 'no further reads after abort');

  let fetch_calls = 0;
  const response = { ok: true, status: 200 };
  const fetch_impl = async () => {
    fetch_calls += 1;
    return response;
  };
  const aborted = new AbortController();
  aborted.abort();
  await assert.rejects(
    upload_file('http://tab5/up', new File([bytes_of('abc')], 'abc.bin'), {
      signal: aborted.signal,
      fetchImpl: fetch_impl,
    }),
    (error) => error.name === 'AbortError',
  );
  assert.equal(fetch_calls, 0, 'no POST after a cancelled pre-hash');
});

test('invalid file-like inputs and short reads are typed failures', async () => {
  await assert.rejects(sha256_hex_of_file({}, { yieldFn: no_yield }), TypeError);
  await assert.rejects(sha256_hex_of_file(null, { yieldFn: no_yield }), TypeError);
  await assert.rejects(
    sha256_hex_of_file(new FakeFile(4, { shortRead: true }), { chunkBytes: 4, yieldFn: no_yield }),
    /short_read/,
  );
  await assert.rejects(sha256_hex_of_file(new FakeFile(4), { chunkBytes: 0, yieldFn: no_yield }), RangeError);
});

test('upload helper hashes first, sends body:File, no manual Content-Length', async () => {
  const file = new File([bytes_of('abc')], 'abc.bin');
  const calls = [];
  const response = { ok: true, status: 200 };
  const fetch_impl = async (url, init) => {
    calls.push({ url, init });
    return response;
  };
  const result = await upload_file('http://tab5/control/upload', file, { fetchImpl: fetch_impl, chunkBytes: 2 });
  assert.equal(result, response);
  assert.equal(calls.length, 1);
  const { url, init } = calls[0];
  assert.equal(url, 'http://tab5/control/upload');
  assert.equal(init.method, 'POST');
  assert.equal(init.body, file, 'body must be the File itself');
  assert.equal(init.headers[EXPECTED_HASH_HEADER], ABC_SHA256);
  for (const key of Object.keys(init.headers))
    assert.ok(key.toLowerCase() !== 'content-length', 'Content-Length must not be set manually');
  assert.equal(init.duplex, undefined, 'no streaming/chunked body');
  assert.equal(init.headers['Content-Range'], undefined, 'no resume/partial upload');
  assert.equal(init.headers['Range'], undefined, 'no Range');
});

test('header name is configurable but the digest stays lowercase 64 hex', async () => {
  const file = new File([bytes_of('abc')], 'abc.bin');
  let seen = null;
  const fetch_impl = async (_url, init) => {
    seen = init;
    return { ok: true };
  };
  await upload_file('http://tab5/up', file, { headerName: 'X-Expected-Sha256', fetchImpl: fetch_impl });
  const value = seen.headers['X-Expected-Sha256'];
  assert.match(value, HEX64);
  assert.equal(value, value.toLowerCase());
  assert.ok(!value.includes('\0'));
});

test('abort while a chunk read is pending rejects before update/progress', async () => {
  const controller = new AbortController();
  let progress = 0;
  const file = {
    size: 8,
    slice(start, end) {
      return {
        arrayBuffer() {
          controller.abort(); /* abort while this read is in flight */
          return Promise.resolve(new Uint8Array(end - start).buffer);
        },
      };
    },
  };
  await assert.rejects(
    sha256_hex_of_file(file, {
      chunkBytes: 8,
      signal: controller.signal,
      onProgress: () => {
        progress += 1;
      },
      yieldFn: no_yield,
    }),
    (error) => error.name === 'AbortError',
  );
  assert.equal(progress, 0, 'no progress after an in-flight abort');
});

test('yields once per chunk and reports exact progress', async () => {
  const file = new FakeFile(10, { maxSlice: 4 });
  let yields = 0;
  const progress = [];
  const digest = await sha256_hex_of_file(file, {
    chunkBytes: 4,
    yieldFn: async () => {
      yields += 1;
    },
    onProgress: (done, total) => progress.push([done, total]),
  });
  assert.equal(file.slices.length, 3);
  assert.equal(yields, 3);
  assert.deepEqual(progress, [
    [4, 10],
    [8, 10],
    [10, 10],
  ]);
  assert.equal(digest, Buffer.from(sha256(pattern_bytes(10))).toString('hex'));
});

test('sources are local ESM, no remote/WebCrypto, default header canonical, relative URL kept', async () => {
  const root = new URL('../../../web/portal/', import.meta.url);
  const hash_source = await readFile(new URL('portal_hash.mjs', root), 'utf8');
  const upload_source = await readFile(new URL('portal_upload.mjs', root), 'utf8');
  assert.match(hash_source, /from '\.\/vendor\/noble-hashes\/sha2\.js'/);
  for (const source of [hash_source, upload_source]) {
    assert.ok(!/from\s+['"]https?:/i.test(source), 'no remote import');
    assert.ok(!/import\s*\(/i.test(source), 'no dynamic import');
    assert.ok(!/crypto\.subtle/.test(source), 'no WebCrypto');
    assert.ok(!/WebAssembly/.test(source), 'no WASM');
  }
  assert.equal(EXPECTED_HASH_HEADER, 'X-Portal-Sha256');

  const file = new File([bytes_of('abc')], 'abc.bin');
  let seen = null;
  await upload_file('/control/upload', file, {
    fetchImpl: async (url, init) => {
      seen = { url, init };
      return { ok: true };
    },
  });
  assert.equal(seen.url, '/control/upload');
  assert.equal(seen.init.body, file);
  assert.equal(Object.keys(seen.init.headers).length, 1);
  assert.equal(seen.init.headers[EXPECTED_HASH_HEADER], ABC_SHA256);
});
