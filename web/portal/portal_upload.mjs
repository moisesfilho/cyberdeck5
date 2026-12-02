/**
 * Portal upload helper: pre-hash the File locally, then POST the File itself.
 *
 * The body is the original File object (`body: File`), so the browser sets the
 * exact `Content-Length`/framing. This helper never sets `Content-Length`,
 * never uses a ReadableStream/chunked body and never resumes/offsets: the
 * upload is always the whole file from offset 0.
 *
 * The header carries the client's expected digest; the server must recompute
 * and compare it before publishing (server-side part lives elsewhere).
 */

import { abort_error, sha256_hex_of_file } from './portal_hash.mjs';

/** Authenticated-envelope header used by the future HTTP handler. */
export const EXPECTED_HASH_HEADER = 'X-Portal-Sha256';

/**
 * @param {string} url same-origin upload endpoint
 * @param {File} file
 * @param {{headerName?:string, chunkBytes?:number, signal?:AbortSignal,
 *          onProgress?:(done:number,total:number)=>void,
 *          fetchImpl?:typeof fetch}} [options]
 * @returns {Promise<Response>}
 */
export async function upload_file(url, file, options = {}) {
  const { signal, onProgress, chunkBytes } = options;
  const header_name = options.headerName ?? EXPECTED_HASH_HEADER;
  const fetch_impl = options.fetchImpl ?? globalThis.fetch;
  if (typeof fetch_impl !== 'function') throw new TypeError('missing_fetch');

  /* Cancelling during the pre-hash must never start a POST. */
  if (signal?.aborted) throw abort_error();
  const digest = await sha256_hex_of_file(file, { signal, onProgress, chunkBytes });
  if (signal?.aborted) throw abort_error();

  // body: File -> the browser computes Content-Length itself. No manual header,
  // no duplex/stream, no resume.
  return fetch_impl(url, {
    method: 'POST',
    body: file,
    headers: { [header_name]: digest },
    signal,
  });
}
