import webSocket from '@ohos.net.webSocket';
import type { WebSocketLike } from '@chirp/app-protocol/chirp_client';

/**
 * Harmony implementation of WebSocketLike (@ohos.net.webSocket): the browser-side default
 * factory `new WebSocket(url)` starts the connection right at construction, and the protocol
 * core (ChirpClient) depends on that lifecycle — it assigns onopen/onmessage/onclose/onerror
 * only after the factory returns — so connect must self-start inside the constructor here,
 * or the connection is never dialed.
 *
 * Event objects take the "minimal literal + cast to the contract event shape" route: the
 * protocol core only reads message.data (chirp_client.ts:198), the payloads of
 * open/close/error are ignored wholesale, and Harmony has no DOM Event constructor to build
 * real events. All event types are extracted from the contract via Parameters<>, with no
 * named DOM types in this file.
 */
type OpenEvent = Parameters<NonNullable<WebSocketLike['onopen']>>[0];
type MessageEventShape = Parameters<NonNullable<WebSocketLike['onmessage']>>[0];
type CloseEventShape = Parameters<NonNullable<WebSocketLike['onclose']>>[0];
type ErrorEventShape = Parameters<NonNullable<WebSocketLike['onerror']>>[0];

export class HarmonyWebSocket implements WebSocketLike {
  binaryType: string = 'arraybuffer';
  onopen: ((ev: OpenEvent) => void) | null = null;
  onmessage: ((ev: MessageEventShape) => void) | null = null;
  onclose: ((ev: CloseEventShape) => void) | null = null;
  onerror: ((ev: ErrorEventShape) => void) | null = null;

  private readonly ws: webSocket.WebSocket;
  private closedByUs: boolean = false;

  constructor(url: string) {
    this.ws = webSocket.createWebSocket();
    this.wireEvents();
    // fire-and-forget: failures go through onerror/onclose (the protocol core's state machine handles reconnection).
    this.ws.connect(url, (err: Error | undefined) => {
      if (err) this.emitError(err.message);
    });
  }

  send(data: ArrayBufferView): void {
    // ArrayBufferView → ArrayBuffer copy (the view may be only a segment of the buffer).
    const view = data as Uint8Array;
    const buffer = view.buffer.slice(view.byteOffset, view.byteOffset + view.byteLength) as ArrayBuffer;
    this.ws.send(buffer, (err: Error | undefined) => {
      if (err) this.emitError(err.message);
    });
  }

  close(code?: number, reason?: string): void {
    this.closedByUs = true;
    // Closing a socket that never opened errors: the semantics of close are "expect no
    // further events"; the protocol core has already wrapped up as closed, so no need to propagate.
    this.ws.close(code ?? 1000, reason ?? '', (_err: Error | undefined) => {});
  }

  private wireEvents(): void {
    this.ws.on('open', () => {
      this.onopen?.({} as OpenEvent);
    });
    this.ws.on('message', (_err: Error | undefined, value: string | ArrayBuffer) => {
      if (!this.onmessage) return;
      // Text frames can only come from a non-protocol surface of the server (the protocol
      // core only sends binary); hand them to framing as bytes too, with no second decoding
      // path in the adapter.
      const data: ArrayBuffer =
        typeof value === 'string' ? encodeToBuffer(value) : value;
      this.onmessage({ data } as MessageEventShape);
    });
    this.ws.on('close', (_err: Error | undefined, value: webSocket.CloseResult) => {
      const handler = this.onclose;
      this.onclose = null;
      handler?.({
        code: value?.code ?? 1006,
        reason: value?.reason ?? '',
        wasClean: this.closedByUs,
      } as CloseEventShape);
    });
    this.ws.on('error', (err: Error | undefined) => {
      this.emitError(err?.message ?? 'websocket error');
    });
  }

  private emitError(message: string): void {
    this.onerror?.({ message } as ErrorEventShape);
  }
}

function encodeToBuffer(text: string): ArrayBuffer {
  return new TextEncoder().encode(text).buffer as ArrayBuffer;
}
