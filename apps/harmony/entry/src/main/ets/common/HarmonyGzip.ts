import { zlib } from '@ohos.zlib';
import { setGzipDecompressor } from '@chirp/app-protocol/gzip';

/** Same decompression cap as the shared protocol core in apps/shared/protocol/src/gzip.ts. */
const MAX_DECOMPRESSED_BYTES = 16 * 1024 * 1024;

/** Same semantics as the shared protocol core's GzipError: empty input / corrupt container / over the cap uniformly error. */
class HarmonyGzipError extends Error {}

/**
 * Harmony platform gzip decompressor (@ohos.zlib, API 12 low-level streaming Zip interface).
 *
 * The ArkTS runtime has no DecompressionStream (the web Compression Streams standard API),
 * so the shared protocol core's default decompressor cannot work here. The shared side left a
 * setGzipDecompressor injection seam; this module installs the platform implementation during
 * AppServices assembly, and the GET_HISTORY unwrap hook still goes through the shared msg_map —
 * zero protocol fork.
 *
 * zlib semantics: adding 16 to windowBits above 15 in inflateInit2 makes it decode only the
 * gzip container (31 = 16 + 15); the decompressed output size is unknown, so a destination
 * buffer is allocated once at the 16 MiB cap; if one inflate pass does not return STREAM_END
 * (buffer too small = over the cap, or corrupt/truncated container) it errors — symmetric with
 * the server's 16 MiB compression cap. History lists are far below that cap, so a single
 * buffer and pass suffice, with no streaming continuation loop.
 *
 * Symbol check (2026-10-15): the 12 symbols used by this file were each checked against OpenHarmony's
 * `interface_sdk-js/api/@ohos.zlib.d.ts` — `createZipSync(): Zip`,
 * `Zip.inflateInit2(strm: ZStream, windowBits: int)`, `Zip.inflate(strm, flush:
 * CompressFlushMode)`, `Zip.inflateEnd(strm: ZStream)` (all four @since 12
 * dynamic, matching this project's compatibleSdkVersion 5.0.0(12)), `ReturnStatus.OK=0`
 * / `STREAM_END=1`, `CompressFlushMode.FINISH=4`, and ZStream's nextIn/nextOut
 * (`ArrayBuffer`), availableIn/availableOut(`int`), totalOut(`long`) all exist.
 * `totalOut` is declared `long` in the d.ts (the official API doc table says `number`);
 * feeding it directly to `ArrayBuffer.slice(begin: number)` risks a type mismatch, so
 * explicit `Number()` normalization is used — valid whether `long` resolves to number or bigint.
 *
 * Boundary: the above is a **static symbol-level check**, not compile verification — there is
 * no OHOS toolchain in this environment; the first task once the toolchain is available is
 * still to compile this file.
 */
export async function harmonyGzipDecompress(bytes: Uint8Array): Promise<Uint8Array> {
  if (bytes.length === 0) {
    throw new HarmonyGzipError('gzip: empty input');
  }
  const zip = zlib.createZipSync();
  const dest = new ArrayBuffer(MAX_DECOMPRESSED_BYTES);
  // The shared core hands the messagesGzip field in as a view over the wire
  // buffer (the protobuf reader returns buf.subarray(start, end) — a nonzero
  // byteOffset), while the zlib stream wants a buffer whose base is the view's
  // own first byte. Copy the exact span first — the same fresh-buffer move the
  // web decoder makes when enqueueing its source.
  const span = bytes.slice();
  const strm: zlib.ZStream = {
    nextIn: span.buffer as ArrayBuffer,
    availableIn: span.byteLength,
    nextOut: dest,
    availableOut: MAX_DECOMPRESSED_BYTES,
  };
  const init = await zip.inflateInit2(strm, 31);
  if (init !== zlib.ReturnStatus.OK) {
    throw new HarmonyGzipError('gzip: init failed');
  }
  try {
    const status = await zip.inflate(strm, zlib.CompressFlushMode.FINISH);
    if (status !== zlib.ReturnStatus.STREAM_END) {
      throw new HarmonyGzipError('gzip: corrupt, truncated, or over the cap');
    }
    // totalOut = actual decompressed byte count (declared long in the d.ts); Number() normalizes it
    // to the number slice requires, then copies out the exact span so the 16 MiB buffer is released promptly.
    return new Uint8Array(dest.slice(0, Number(strm.totalOut ?? 0)));
  } finally {
    await zip.inflateEnd(strm);
  }
}

/** Called once during AppServices assembly: installs the platform decompressor into the shared protocol core's injection seam. */
export function installHarmonyGzipDecompressor(): void {
  setGzipDecompressor(harmonyGzipDecompress);
}
