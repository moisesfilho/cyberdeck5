/**
 * Browser-side incremental SHA-256 for portal uploads.
 *
 * Uses the vendored, pinned and audited @noble/hashes ESM subset (same-origin
 * relative import; no CDN, no WASM, no Web Crypto). The file is read with
 * `File.slice()` in fixed chunks, so memory stays O(chunk) instead of O(file),
 * and the event loop yields between chunks so the UI can paint/cancel.
 *
 * The digest is the client's declaration only: the server must recompute it
 * over the received bytes before publishing (that part is not implemented here).
 */

import { sha256 } from './vendor/noble-hashes/sha2.js';

/** Whole FAT file domain: 0..0xFFFFFFFF (no 2 GiB product cap). */
export const MAX_UPLOAD_BYTES = 0xffffffff;

/** Fixed read chunk. 4 MiB keeps SHA-256 streaming fast without buffering the file. */
export const DEFAULT_CHUNK_BYTES = 4 * 1024 * 1024;

const HEX = '0123456789abcdef';

export function abort_error() {
  if (typeof DOMException === 'function') return new DOMException('aborted', 'AbortError');
  const error = new Error('aborted');
  error.name = 'AbortError';
  return error;
}

function throw_if_aborted(signal) {
  if (signal?.aborted) throw abort_error();
}

/**
 * Validates the declared size before any read: safe integer, 0..MAX_UPLOAD_BYTES.
 * Throws RangeError('invalid_size') or RangeError('size_too_large').
 */
export function validate_file_size(size) {
  if (typeof size !== 'number' || !Number.isSafeInteger(size) || size < 0)
    throw new RangeError('invalid_size');
  if (size > MAX_UPLOAD_BYTES) throw new RangeError('size_too_large');
  return size;
}

function file_like(file) {
  return (
    file !== null &&
    typeof file === 'object' &&
    typeof file.size === 'number' &&
    typeof file.slice === 'function'
  );
}

function to_hex(bytes) {
  let hex = '';
  for (const byte of bytes) hex += HEX[byte >> 4] + HEX[byte & 0x0f];
  return hex;
}

async function default_yield() {
  await new Promise((resolve) => setTimeout(resolve, 0));
}

/**
 * Incremental SHA-256 of a File-like object.
 *
 * @param {{size:number, slice:(start:number,end:number)=>{arrayBuffer:()=>Promise<ArrayBuffer>}}} file
 * @param {{chunkBytes?:number, signal?:AbortSignal, onProgress?:(done:number,total:number)=>void,
 *          yieldFn?:()=>Promise<void>}} [options]
 * @returns {Promise<string>} exactly 64 lowercase hex characters
 */
export async function sha256_hex_of_file(file, options = {}) {
  const { signal, onProgress } = options;
  const chunk_bytes = options.chunkBytes ?? DEFAULT_CHUNK_BYTES;
  const yield_fn = options.yieldFn ?? default_yield;
  if (!file_like(file)) throw new TypeError('invalid_file');
  if (!Number.isSafeInteger(chunk_bytes) || chunk_bytes <= 0) throw new RangeError('invalid_chunk');
  const size = validate_file_size(file.size);
  throw_if_aborted(signal);

  const hasher = sha256.create();
  let offset = 0;
  while (offset < size) {
    throw_if_aborted(signal);
    const end = Math.min(offset + chunk_bytes, size);
    const part = file.slice(offset, end);
    if (part === null || typeof part !== 'object' || typeof part.arrayBuffer !== 'function')
      throw new TypeError('invalid_file');
    const buffer = await part.arrayBuffer();
    throw_if_aborted(signal);
    const bytes = new Uint8Array(buffer);
    if (bytes.length !== end - offset) throw new Error('short_read');
    hasher.update(bytes);
    offset = end;
    onProgress?.(offset, size);
    await yield_fn();
  }
  throw_if_aborted(signal);
  return to_hex(hasher.digest());
}
