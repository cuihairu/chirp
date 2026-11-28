import { DevicesPresenceNotify, LoginRequest, LoginResponse } from '@chirp/proto/auth';
import {
  ChannelType,
  ChatMessage,
  CoordMetadata,
  GetDmRestrictionRequest,
  GetDmRestrictionResponse,
  GroupMemberAliasUpdatedNotify,
  GroupMemberMutedNotify,
  MsgType,
  ReportMessageRequest,
  ReportMessageResponse,
  SearchMessageRequest,
  SearchMessageResponse,
  SendMessageRequest,
  SendMessageResponse,
  SetDmRestrictionRequest,
  SetDmRestrictionResponse,
  SetGroupMuteRequest,
  SetGroupMuteResponse,
  SetMemberAliasRequest,
  SetMemberAliasResponse,
} from '@chirp/proto/chat';
import { ErrorCode } from '@chirp/proto/common';
import { KickNotify } from '@chirp/proto/auth';
import { PresenceNotify } from '@chirp/proto/social';
import { MsgID, Packet } from '@chirp/proto/gateway';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ChirpClient, WebSocketLike } from './chirp_client';
import { encodeFrame } from './frame';
import { ChatPipeline } from './chat_pipeline';
import { MemoryMessageStore } from './hooks';
import { WordFilterInterceptor, parseWordLexicon } from './word_filter';

/**
 * Same fake as chirp_client.test.ts: the test drives the server side
 * (serverOpen / serverFrame) and inspects `sent` for what hit the wire.
 */
class FakeSocket implements WebSocketLike {
  binaryType = 'blob';
  onopen: ((ev: Event) => void) | null = null;
  onmessage: ((ev: MessageEvent) => void) | null = null;
  onclose: ((ev: CloseEvent) => void) | null = null;
  onerror: ((ev: Event) => void) | null = null;
  sent: Uint8Array[] = [];
  closed = false;

  static instances: FakeSocket[] = [];

  constructor(public url: string) {
    FakeSocket.instances.push(this);
  }

  send(data: ArrayBufferView): void {
    this.sent.push(new Uint8Array(data.buffer, data.byteOffset, data.byteLength).slice());
  }

  close(): void {
    if (this.closed) return;
    this.closed = true;
    this.onclose?.(new CloseEvent('close'));
  }

  serverOpen(): void {
    this.onopen?.(new Event('open'));
  }

  serverFrame(msgId: MsgID, sequence: number, body: Uint8Array): void {
    const packet = Packet.encode(Packet.fromPartial({ msgId, sequence, body })).finish();
    this.onmessage?.({ data: encodeFrame(packet) } as unknown as MessageEvent);
  }

  lastSentPacket(): Packet {
    const frame = this.sent.at(-1)!;
    const length = new DataView(frame.buffer).getUint32(0, false);
    return Packet.decode(frame.slice(4, 4 + length));
  }
}

async function makeHarness(
  run: (client: ChirpClient, pipeline: ChatPipeline, ws: FakeSocket) => Promise<void>,
  level?: () => number,
): Promise<void> {
  const client = new ChirpClient({
    url: 'ws://chat.test/ws',
    wsFactory: (url) => new FakeSocket(url),
    reconnectBaseMs: 5,
    reconnectMaxMs: 10,
  });
  const pipeline = new ChatPipeline({
    conn: client,
    selfId: () => 'u1',
    deviceId: () => 'dev-web',
    level,
  });
  pipeline.setStore(new MemoryMessageStore());
  pipeline.start();
  const opening = client.connect();
  FakeSocket.instances.at(-1)!.serverOpen();
  await opening;
  await run(client, pipeline, FakeSocket.instances.at(-1)!);
}

/** Settles whatever request the client sent last (login, send, …). */
function settle(ws: FakeSocket, msgId: MsgID, body: Uint8Array): void {
  ws.serverFrame(msgId, ws.lastSentPacket().sequence, body);
}

function loginResp(code: ErrorCode, userId: string): Uint8Array {
  return LoginResponse.encode(LoginResponse.fromPartial({ code, userId })).finish();
}

function sendResp(code: ErrorCode): Uint8Array {
  return SendMessageResponse.encode(SendMessageResponse.fromPartial({ code })).finish();
}

/** Drains the pending microtask chain (await hops inside login()'s renew path). */
async function flushMicrotasks(times = 10): Promise<void> {
  for (let i = 0; i < times; i++) await Promise.resolve();
}

function chatMsg(id: string, senderId: string, content: string, timestamp: number): Uint8Array {
  return ChatMessage.encode(
    ChatMessage.fromPartial({
      messageId: id,
      senderId,
      channelType: ChannelType.PRIVATE,
      channelId: `${senderId}|u1`,
      content: new TextEncoder().encode(content),
      timestamp,
    }),
  ).finish();
}

beforeEach(() => {
  vi.useFakeTimers();
  FakeSocket.instances = [];
});

afterEach(() => {
  vi.useRealTimers();
});

describe('ChatPipeline send pipeline', () => {
  it('sends to the wire with normalized private channel and reply id', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const pending = pipeline.login('u1');
      settle(ws, MsgID.LOGIN_RESP, loginResp(ErrorCode.OK, 'u1'));
      expect(await pending).toBe(ErrorCode.OK);

      const sending = pipeline.send(
        { channelType: ChannelType.PRIVATE, receiverId: 'peer9', replyToMessageId: 'm-42' },
        'gg',
      );
      const req = SendMessageRequest.decode(ws.lastSentPacket().body);
      expect(ws.lastSentPacket().msgId).toBe(MsgID.SEND_MESSAGE_REQ);
      expect(req.senderId).toBe('u1');
      expect(req.receiverId).toBe('peer9');
      expect(req.channelType).toBe(ChannelType.PRIVATE);
      expect(req.channelId).toBe('peer9|u1'); // sorted pair, server parity
      expect(req.msgType).toBe(MsgType.TEXT);
      expect(req.replyToMessageId).toBe('m-42');
      expect(new TextDecoder().decode(req.content)).toBe('gg');

      settle(ws, MsgID.SEND_MESSAGE_RESP, sendResp(ErrorCode.OK));
      const resp = await sending;
      expect(resp.code).toBe(ErrorCode.OK);
    });
  });

  it('passes /-text through when no handlers are registered', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const sending = pipeline.send(
        { channelType: ChannelType.PRIVATE, receiverId: 'p' },
        '/dance',
      );
      expect(ws.lastSentPacket().msgId).toBe(MsgID.SEND_MESSAGE_REQ);
      settle(ws, MsgID.SEND_MESSAGE_RESP, sendResp(ErrorCode.OK));
      await sending;
    });
  });

  it('consumes /-commands locally: hit and miss both stay off the wire', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const hit = pipeline.registerCommand({ name: 'trade', execute: () => true });
      const miss = pipeline.registerCommand({ name: 'trade', execute: () => false });
      for (const text of ['/trade alice 100', '/nothing here']) {
        const before = ws.sent.length;
        await expect(
          pipeline.send({ channelType: ChannelType.PRIVATE, receiverId: 'p' }, text),
        ).rejects.toMatchObject({ kind: 'blocked' });
        expect(ws.sent.length).toBe(before);
      }
      hit();
      miss();
    });
  });

  it('interceptor rewrites reach the wire; drops and throws never do', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      pipeline.setInterceptor({
        onBeforeSend: (req) => {
          req.content = new TextEncoder().encode('rewritten');
          return true;
        },
      });
      const sending = pipeline.send({ channelType: ChannelType.PRIVATE, receiverId: 'p' }, 'raw');
      const req = SendMessageRequest.decode(ws.lastSentPacket().body);
      expect(new TextDecoder().decode(req.content)).toBe('rewritten');
      settle(ws, MsgID.SEND_MESSAGE_RESP, sendResp(ErrorCode.OK));
      await sending;

      pipeline.setInterceptor({ onBeforeSend: () => false });
      const before = ws.sent.length;
      await expect(
        pipeline.send({ channelType: ChannelType.PRIVATE, receiverId: 'p' }, 'x'),
      ).rejects.toMatchObject({ kind: 'blocked' });
      expect(ws.sent.length).toBe(before);

      pipeline.setInterceptor({
        onBeforeSend: () => {
          throw new Error('hook bug');
        },
      });
      await expect(
        pipeline.send({ channelType: ChannelType.PRIVATE, receiverId: 'p' }, 'x'),
      ).rejects.toMatchObject({ kind: 'blocked' });
      expect(ws.sent.length).toBe(before);
    });
  });

  it('word filter interceptor rewrites before the wire and the archive', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      pipeline.setInterceptor(
        new WordFilterInterceptor({ terms: parseWordLexicon(['damn']) }),
      );
      const store = new MemoryMessageStore();
      pipeline.setStore(store);

      const sending = pipeline.send(
        { channelType: ChannelType.PRIVATE, receiverId: 'p' }, 'well damn, hi');
      const req = SendMessageRequest.decode(ws.lastSentPacket().body);
      expect(new TextDecoder().decode(req.content)).toBe('well **, hi');
      settle(ws, MsgID.SEND_MESSAGE_RESP, sendResp(ErrorCode.OK));
      await sending;

      const local = store.load(ChannelType.PRIVATE, 'p|u1', 10);
      expect(new TextDecoder().decode(local[0].content)).toBe('well **, hi');

      // reject hit = blocked locally, zero packets sent.
      pipeline.setInterceptor(
        new WordFilterInterceptor({ terms: ['banned'], policy: 'reject' }));
      const before = ws.sent.length;
      await expect(
        pipeline.send({ channelType: ChannelType.PRIVATE, receiverId: 'p' }, 'banned goods'),
      ).rejects.toMatchObject({ kind: 'blocked' });
      expect(ws.sent.length).toBe(before);
    });
  });

  it('validates in the C++ order: connection first, then arguments', async () => {
    await makeHarness(async (client, pipeline) => {
      // Argument checks fire while connected (C# ArgumentException parity).
      await expect(
        pipeline.send({ channelType: ChannelType.PRIVATE }, 'x'),
      ).rejects.toThrow(TypeError);
      await expect(
        pipeline.send({ channelType: ChannelType.TEAM }, 'x'),
      ).rejects.toThrow(TypeError);
      await expect(
        pipeline.send({ channelType: ChannelType.PRIVATE, receiverId: 'p' }, ''),
      ).rejects.toThrow(RangeError);

      client.disconnect(); // …but the status check wins over all of them
      await expect(
        pipeline.send({ channelType: ChannelType.PRIVATE }, ''),
      ).rejects.toMatchObject({ kind: 'closed' });
    });
  });

  it('searchMessages: wire round-trip with the full option surface', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const pending = pipeline.searchMessages('天气', {
        channelId: 'world',
        contentTypes: [1],
        beforeTimestamp: 100,
        beforeMessageId: 'm9',
        limit: 5,
      });
      expect(ws.lastSentPacket().msgId).toBe(MsgID.SEARCH_MESSAGE_REQ);
      const req = SearchMessageRequest.decode(ws.lastSentPacket().body);
      expect(req.keyword).toBe('天气');
      expect(req.channelId).toBe('world');
      expect(req.contentTypes).toEqual([1]);
      expect(req.beforeTimestamp).toBe(100);
      expect(req.beforeMessageId).toBe('m9');
      expect(req.limit).toBe(5);

      settle(ws, MsgID.SEARCH_MESSAGE_RESP, SearchMessageResponse.encode(
        SearchMessageResponse.fromPartial({
          code: ErrorCode.OK,
          matches: [{
            messageId: 'm1',
            channelId: 'world',
            senderId: 'u9',
            msgType: 1,
            timestamp: 100,
            content: '今天天气不错',
          }],
          hasMore: true,
        }),
      ).finish());
      const resp = await pending;
      expect(resp.code).toBe(ErrorCode.OK);
      expect(resp.matches.length).toBe(1);
      expect(resp.matches[0].messageId).toBe('m1');
      expect(resp.matches[0].content).toBe('今天天气不错');
      expect(resp.hasMore).toBe(true);
    });
  });

  it('searchMessages validates connection first, then keyword (C++ order)', async () => {
    await makeHarness(async (client, pipeline) => {
      // Argument check fires while connected (C++ RangeError parity).
      await expect(pipeline.searchMessages('')).rejects.toThrow(RangeError);

      client.disconnect(); // …but the status check wins over it
      await expect(
        pipeline.searchMessages('天气'),
      ).rejects.toMatchObject({ kind: 'closed' });
    });
  });

  it('setMemberAlias: wire round-trip; empty alias = clear passthrough', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const pending = pipeline.setMemberAlias('g1', 'u9', '');
      expect(ws.lastSentPacket().msgId).toBe(MsgID.SET_MEMBER_ALIAS_REQ);
      const req = SetMemberAliasRequest.decode(ws.lastSentPacket().body);
      expect(req.groupId).toBe('g1');
      expect(req.targetUserId).toBe('u9');
      expect(req.alias).toBe(''); // clear-alias passthrough

      settle(ws, MsgID.SET_MEMBER_ALIAS_RESP, SetMemberAliasResponse.encode(
        SetMemberAliasResponse.fromPartial({
          code: ErrorCode.OK,
          groupId: 'g1',
          userId: 'u9',
          alias: '',
        }),
      ).finish());
      const resp = await pending;
      expect(resp.code).toBe(ErrorCode.OK);
      expect(resp.alias).toBe(''); // echo of the cleared alias
    });
  });

  it('setGroupMute: wire round-trip; duration 0 = unmute passthrough', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const pending = pipeline.setGroupMute('g1', 'u9', 3600);
      expect(ws.lastSentPacket().msgId).toBe(MsgID.SET_GROUP_MUTE_REQ);
      const req = SetGroupMuteRequest.decode(ws.lastSentPacket().body);
      expect(req.groupId).toBe('g1');
      expect(req.targetUserId).toBe('u9');
      expect(req.durationSec).toBe(3600);

      settle(ws, MsgID.SET_GROUP_MUTE_RESP, SetGroupMuteResponse.encode(
        SetGroupMuteResponse.fromPartial({
          code: ErrorCode.OK,
          groupId: 'g1',
          userId: 'u9',
          mutedUntilTs: 1700000000000,
        }),
      ).finish());
      const resp = await pending;
      expect(resp.code).toBe(ErrorCode.OK);
      expect(resp.mutedUntilTs).toBe(1700000000000);

      // unmute: duration 0 rides the same spec
      const unmute = pipeline.setGroupMute('g1', 'u9', 0);
      settle(ws, MsgID.SET_GROUP_MUTE_RESP, SetGroupMuteResponse.encode(
        SetGroupMuteResponse.fromPartial({ code: ErrorCode.OK, mutedUntilTs: 0 }),
      ).finish());
      expect((await unmute).mutedUntilTs).toBe(0);
    });
  });

  it('reportMessage: wire round-trip; empty messageId is a client-side RangeError', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      // Argument check fires while connected (C++ INVALID_PARAM parity).
      await expect(pipeline.reportMessage('')).rejects.toThrow(RangeError);

      const pending = pipeline.reportMessage('m1', 'spam');
      expect(ws.lastSentPacket().msgId).toBe(MsgID.REPORT_MESSAGE_REQ);
      const req = ReportMessageRequest.decode(ws.lastSentPacket().body);
      expect(req.messageId).toBe('m1');
      expect(req.reason).toBe('spam');

      settle(ws, MsgID.REPORT_MESSAGE_RESP, ReportMessageResponse.encode(
        ReportMessageResponse.fromPartial({ code: ErrorCode.OK, reportCount: 2 }),
      ).finish());
      const resp = await pending;
      expect(resp.code).toBe(ErrorCode.OK);
      expect(resp.reportCount).toBe(2);

      // reason is optional: the default empty string rides the same spec.
      const plain = pipeline.reportMessage('m2');
      settle(ws, MsgID.REPORT_MESSAGE_RESP, ReportMessageResponse.encode(
        ReportMessageResponse.fromPartial({ code: ErrorCode.OK, reportCount: 1 }),
      ).finish());
      expect((await plain).reportCount).toBe(1);
    });
  });

  it('dm restriction: set/get wire round-trip; enabled echo on both', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const pending = pipeline.setDmRestriction(true);
      expect(ws.lastSentPacket().msgId).toBe(MsgID.SET_DM_RESTRICTION_REQ);
      const req = SetDmRestrictionRequest.decode(ws.lastSentPacket().body);
      expect(req.enabled).toBe(true);

      settle(ws, MsgID.SET_DM_RESTRICTION_RESP, SetDmRestrictionResponse.encode(
        SetDmRestrictionResponse.fromPartial({ code: ErrorCode.OK, enabled: true }),
      ).finish());
      const resp = await pending;
      expect(resp.code).toBe(ErrorCode.OK);
      expect(resp.enabled).toBe(true);

      // get: empty request body, response carries the current switch state.
      const reading = pipeline.getDmRestriction();
      expect(ws.lastSentPacket().msgId).toBe(MsgID.GET_DM_RESTRICTION_REQ);
      const getReq = GetDmRestrictionRequest.decode(ws.lastSentPacket().body);
      expect(Object.keys(getReq)).toEqual([]); // GET body carries no fields
      settle(ws, MsgID.GET_DM_RESTRICTION_RESP, GetDmRestrictionResponse.encode(
        GetDmRestrictionResponse.fromPartial({ code: ErrorCode.OK, enabled: true }),
      ).finish());
      const state = await reading;
      expect(state.code).toBe(ErrorCode.OK);
      expect(state.enabled).toBe(true);
    });
  });

  it('archives both directions newest-first; unread is 0 without tracking', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const pending = pipeline.login('u1');
      settle(ws, MsgID.LOGIN_RESP, loginResp(ErrorCode.OK, 'u1'));
      await pending;

      const sending = pipeline.send(
        { channelType: ChannelType.PRIVATE, receiverId: 'p9' },
        'out',
      );
      settle(ws, MsgID.SEND_MESSAGE_RESP, sendResp(ErrorCode.OK));
      await sending;

      ws.serverFrame(MsgID.CHAT_MESSAGE_NOTIFY, 0, chatMsg('in-1', 'p9', 'in', Date.now()));

      const history = pipeline.loadHistory(ChannelType.PRIVATE, 'p9|u1', 10);
      expect(history.map((m) => new TextDecoder().decode(m.content))).toEqual(['in', 'out']);
      expect(pipeline.unreadCount(ChannelType.PRIVATE, 'p9|u1')).toBe(0);
    });
  });

  it('receive pipeline: listeners get the message; drop kills the fan-out only', async () => {
    await makeHarness(async (client, pipeline, ws) => {
      const seen: string[] = [];
      const rawCount = { n: 0 };
      const offRaw = client.onNotify(MsgID.CHAT_MESSAGE_NOTIFY, () => rawCount.n++);
      const off = pipeline.addListener({
        onMessageReceived: (msg) => seen.push(new TextDecoder().decode(msg.content)),
      });

      ws.serverFrame(MsgID.CHAT_MESSAGE_NOTIFY, 0, chatMsg('m1', 'p9', 'hello', 5));
      expect(seen).toEqual(['hello']);
      expect(rawCount.n).toBe(1); // raw notify subscribers unaffected

      pipeline.setInterceptor({ onBeforeReceive: () => false });
      ws.serverFrame(MsgID.CHAT_MESSAGE_NOTIFY, 0, chatMsg('m2', 'p9', 'dropped', 6));
      expect(seen).toEqual(['hello']); // listener never saw the drop
      expect(rawCount.n).toBe(2); // …but raw subscribers still did

      off();
      offRaw();
    });
  });
});

describe('ChatPipeline level declaration', () => {
  it('carries the declared level on the LOGIN round', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const pending = pipeline.login('u1');
      settle(ws, MsgID.LOGIN_RESP, loginResp(ErrorCode.OK, 'u1'));
      await pending;
      expect(LoginRequest.decode(ws.lastSentPacket().body).level).toBe(7);
    }, () => 7);
  });

  it('declares 0 when the face provides no level getter', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const pending = pipeline.login('u1');
      settle(ws, MsgID.LOGIN_RESP, loginResp(ErrorCode.OK, 'u1'));
      await pending;
      expect(LoginRequest.decode(ws.lastSentPacket().body).level).toBe(0);
    });
  });
});

describe('ChatPipeline login orchestration', () => {
  it('prefers the explicit token, then falls back to the provider', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const sentTokens = () => LoginRequest.decode(ws.lastSentPacket().body).token;
      pipeline.setProvider({ getToken: () => 'from-provider' });

      const p1 = pipeline.login('u1', 'explicit-token');
      expect(sentTokens()).toBe('explicit-token');
      settle(ws, MsgID.LOGIN_RESP, loginResp(ErrorCode.OK, 'u1'));
      await p1;

      const p2 = pipeline.login('u1');
      expect(sentTokens()).toBe('from-provider');
      settle(ws, MsgID.LOGIN_RESP, loginResp(ErrorCode.OK, 'u1'));
      await p2;
    });
  });

  it('renews exactly once on AUTH_FAILED and fans out the terminal result', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      let renews = 0;
      const authResults: Array<[number, string]> = [];
      const loginResults: Array<[number, string]> = [];
      pipeline.setProvider({
        getToken: () => 'stale',
        renewToken: () => {
          renews++;
          return Promise.resolve('fresh');
        },
        onAuthResult: (code, userId) => authResults.push([code, userId]),
      });
      pipeline.addListener({ onLoginResult: (code, userId) => loginResults.push([code, userId]) });

      const p = pipeline.login('u1');
      expect(LoginRequest.decode(ws.lastSentPacket().body).token).toBe('stale');
      settle(ws, MsgID.LOGIN_RESP, loginResp(ErrorCode.AUTH_FAILED, ''));
      await flushMicrotasks();
      expect(LoginRequest.decode(ws.lastSentPacket().body).token).toBe('fresh');
      settle(ws, MsgID.LOGIN_RESP, loginResp(ErrorCode.OK, 'u1'));
      expect(await p).toBe(ErrorCode.OK);
      expect(renews).toBe(1);
      expect(authResults).toEqual([[ErrorCode.OK, 'u1']]);
      expect(loginResults).toEqual([[ErrorCode.OK, 'u1']]);
    });
  });

  it('renewal failing again ends the login at AUTH_FAILED, once', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      pipeline.setProvider({
        getToken: () => 'stale',
        renewToken: () => Promise.resolve('also-stale'),
      });
      const p = pipeline.login('u1');
      settle(ws, MsgID.LOGIN_RESP, loginResp(ErrorCode.AUTH_FAILED, ''));
      await flushMicrotasks();
      settle(ws, MsgID.LOGIN_RESP, loginResp(ErrorCode.AUTH_FAILED, ''));
      expect(await p).toBe(ErrorCode.AUTH_FAILED);
      expect(ws.sent.length).toBe(2); // two LOGINs, no third
    });
  });

  it('a declining provider ends the login immediately', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      pipeline.setProvider({
        getToken: () => 'stale',
        renewToken: () => Promise.resolve(null),
      });
      const p = pipeline.login('u1');
      settle(ws, MsgID.LOGIN_RESP, loginResp(ErrorCode.AUTH_FAILED, ''));
      await flushMicrotasks();
      expect(await p).toBe(ErrorCode.AUTH_FAILED);
    });
  });
});

describe('ChatPipeline listener wiring', () => {
  it('sees reconnecting/reconnected and the kick reason', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const events: string[] = [];
      let lastDelay = 0;
      let kickReason = '';
      const off = pipeline.addListener({
        onReconnecting: (attempt, delayMs) => {
          events.push(`reconnecting-${attempt}`);
          lastDelay = delayMs;
        },
        onReconnected: () => events.push('reconnected'),
        onKicked: (reason) => {
          kickReason = reason;
          events.push('kicked');
        },
      });

      ws.close(); // transport drop → backoff scheduled synchronously
      expect(events).toEqual(['reconnecting-1']);
      expect(lastDelay).toBeGreaterThan(0);

      await vi.advanceTimersByTimeAsync(20); // fires the 5-10ms reconnect timer
      FakeSocket.instances.at(-1)!.serverOpen();
      expect(events).toEqual(['reconnecting-1', 'reconnected']);

      FakeSocket.instances.at(-1)!.serverFrame(
        MsgID.KICK_NOTIFY,
        0,
        KickNotify.encode(KickNotify.fromPartial({ reason: 'top-up elsewhere' })).finish(),
      );
      expect(kickReason).toBe('top-up elsewhere');
      off();
    });
  });

  it('sends non-private traffic with the explicit channelId and no receiver', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const sending = pipeline.send({ channelType: ChannelType.TEAM, channelId: 'team-7' }, 'hi');
      const req = SendMessageRequest.decode(ws.lastSentPacket().body);
      expect(req.channelType).toBe(ChannelType.TEAM);
      expect(req.channelId).toBe('team-7'); // passed through, not derived
      expect(req.receiverId).toBe('');
      settle(ws, MsgID.SEND_MESSAGE_RESP, sendResp(ErrorCode.OK));
      await sending;
    });
  });

  it('start() is idempotent and stop()/start() rewires cleanly', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const seen: string[] = [];
      const off = pipeline.addListener({
        onMessageReceived: (msg) => seen.push(new TextDecoder().decode(msg.content)),
      });
      pipeline.start(); // second call must not double-subscribe

      ws.serverFrame(MsgID.CHAT_MESSAGE_NOTIFY, 0, chatMsg('m1', 'p9', 'once', 1));
      expect(seen).toEqual(['once']);

      pipeline.stop();
      pipeline.start();
      ws.serverFrame(MsgID.CHAT_MESSAGE_NOTIFY, 0, chatMsg('m2', 'p9', 'again', 2));
      expect(seen).toEqual(['once', 'again']);
      off();
    });
  });

  it('works without a store: sends, receives and queries degrade to no-ops', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      pipeline.setStore(null);
      const seen: string[] = [];
      const off = pipeline.addListener({
        onMessageReceived: (msg) => seen.push(new TextDecoder().decode(msg.content)),
      });

      const sending = pipeline.send(
        { channelType: ChannelType.PRIVATE, receiverId: 'p9' },
        'nostore',
      );
      settle(ws, MsgID.SEND_MESSAGE_RESP, sendResp(ErrorCode.OK));
      await sending;

      ws.serverFrame(MsgID.CHAT_MESSAGE_NOTIFY, 0, chatMsg('m1', 'p9', 'hello', 5));
      expect(seen).toEqual(['hello']);
      expect(pipeline.loadHistory(ChannelType.PRIVATE, 'p9|u1', 10)).toEqual([]);
      expect(pipeline.unreadCount(ChannelType.PRIVATE, 'p9|u1')).toBe(0);
      pipeline.markRead(ChannelType.PRIVATE, 'p9|u1', 'm1'); // no store: no-op
      pipeline.cleanup(0);
      off();
    });
  });

  it('markRead and cleanup forward to a store that implements them', async () => {
    await makeHarness(async (_client, pipeline) => {
      const reads: Array<[ChannelType, string, string]> = [];
      const cleanups: number[] = [];
      pipeline.setStore({
        save: () => undefined,
        load: () => [],
        markRead: (channelType, channelId, messageId) => reads.push([channelType, channelId, messageId]),
        cleanup: (olderThanMs) => cleanups.push(olderThanMs),
      });
      pipeline.markRead(ChannelType.PRIVATE, 'p9|u1', 'm1');
      pipeline.cleanup(1234);
      expect(reads).toEqual([[ChannelType.PRIVATE, 'p9|u1', 'm1']]);
      expect(cleanups).toEqual([1234]);
    });
  });

  it('command forms: no-args hit, same-name handlers chain until one accepts', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const calls: string[] = [];
      const off1 = pipeline.registerCommand({
        name: 'trade',
        execute: () => {
          calls.push('first');
          return false; // declines, the next same-name handler gets a try
        },
      });
      const off2 = pipeline.registerCommand({
        name: 'trade',
        execute: () => {
          calls.push('second');
          return true;
        },
      });
      await expect(
        pipeline.send({ channelType: ChannelType.PRIVATE, receiverId: 'p' }, '/trade'),
      ).rejects.toMatchObject({ kind: 'blocked' });
      expect(calls).toEqual(['first', 'second']);
      expect(ws.sent.length).toBe(0);
      off1();
      off2();
    });
  });

  it('receive interceptor: pass-through keeps the fan-out; throw blocks it', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const seen: string[] = [];
      const off = pipeline.addListener({
        onMessageReceived: (msg) => seen.push(new TextDecoder().decode(msg.content)),
      });

      pipeline.setInterceptor({ onBeforeReceive: () => true });
      ws.serverFrame(MsgID.CHAT_MESSAGE_NOTIFY, 0, chatMsg('m1', 'p9', 'kept', 1));
      expect(seen).toEqual(['kept']);

      pipeline.setInterceptor({
        onBeforeReceive: () => {
          throw new Error('hook bug');
        },
      });
      ws.serverFrame(MsgID.CHAT_MESSAGE_NOTIFY, 0, chatMsg('m2', 'p9', 'dropped', 2));
      expect(seen).toEqual(['kept']); // throwing interceptor = blocking one
      off();
    });
  });

  it('onAfterSend and onAfterReceive fire around the wire in order', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const trail: string[] = [];
      pipeline.setInterceptor({
        onAfterSend: () => trail.push('afterSend'),
        onAfterReceive: () => trail.push('afterReceive'),
      });
      const off = pipeline.addListener({
        onMessageReceived: () => trail.push('listener'),
      });

      const sending = pipeline.send({ channelType: ChannelType.PRIVATE, receiverId: 'p' }, 'x');
      settle(ws, MsgID.SEND_MESSAGE_RESP, sendResp(ErrorCode.OK));
      await sending;
      ws.serverFrame(MsgID.CHAT_MESSAGE_NOTIFY, 0, chatMsg('m1', 'p9', 'in', 1));
      expect(trail).toEqual(['afterSend', 'listener', 'afterReceive']);
      off();
    });
  });

  it('allows a custom msgType on send', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const sending = pipeline.send(
        { channelType: ChannelType.PRIVATE, receiverId: 'p', msgType: MsgType.EMOJI },
        ':)',
      );
      expect(SendMessageRequest.decode(ws.lastSentPacket().body).msgType).toBe(MsgType.EMOJI);
      settle(ws, MsgID.SEND_MESSAGE_RESP, sendResp(ErrorCode.OK));
      await sending;
    });
  });

  it('carries msgType and metadata to the wire and into the local archive', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const metadata = CoordMetadata.encode(
        CoordMetadata.fromPartial({ mapId: 'field-7', x: 120, y: 88, z: 3, label: 'BOSS 刷新点' }),
      ).finish();
      const sending = pipeline.send(
        {
          channelType: ChannelType.PRIVATE,
          receiverId: 'p',
          msgType: MsgType.COORD_LINK,
          metadata,
        },
        'BOSS 刷新点',
      );
      const req = SendMessageRequest.decode(ws.lastSentPacket().body);
      expect(req.msgType).toBe(MsgType.COORD_LINK);
      expect(CoordMetadata.decode(req.metadata ?? new Uint8Array())).toMatchObject({
        mapId: 'field-7',
        x: 120,
        y: 88,
        z: 3,
        label: 'BOSS 刷新点',
      });

      // The local archive copy also carries coordinates, so refreshing the conversation does not degrade to an empty message.
      const archived = pipeline.loadHistory(ChannelType.PRIVATE, 'p|u1', 10);
      expect(archived).toHaveLength(1);
      expect(archived[0].msgType).toBe(MsgType.COORD_LINK);
      expect(CoordMetadata.decode(archived[0].metadata ?? new Uint8Array()).mapId).toBe('field-7');

      settle(ws, MsgID.SEND_MESSAGE_RESP, sendResp(ErrorCode.OK));
      expect(await sending).toMatchObject({ code: ErrorCode.OK });
    });
  });
});

describe('MemoryMessageStore', () => {
  const store = () => new MemoryMessageStore(3); // small cap so eviction is visible

  function msgOf(id: string, timestamp: number): ChatMessage {
    return ChatMessage.fromPartial({
      messageId: id,
      channelType: ChannelType.PRIVATE,
      channelId: 'a|b',
      content: new TextEncoder().encode(id),
      timestamp,
    });
  }

  it('evicts oldest beyond the cap and loads newest-first', () => {
    const s = store();
    for (const [i, id] of ['m1', 'm2', 'm3', 'm4'].entries()) s.save(msgOf(id, i + 1));
    expect(s.load(ChannelType.PRIVATE, 'a|b', 10).map((m) => m.messageId)).toEqual(['m4', 'm3', 'm2']);
  });

  it('stores snapshots, not caller references', () => {
    const s = store();
    const m = msgOf('m1', 1);
    s.save(m);
    m.messageId = 'hijacked'; // caller mutates after save
    expect(s.load(ChannelType.PRIVATE, 'a|b', 10).map((x) => x.messageId)).toEqual(['m1']);
  });

  it('respects limit and rejects a non-positive one', () => {
    const s = store();
    for (const [i, id] of ['m1', 'm2', 'm3'].entries()) s.save(msgOf(id, i + 1));
    expect(s.load(ChannelType.PRIVATE, 'a|b', 2).map((m) => m.messageId)).toEqual(['m3', 'm2']);
    expect(s.load(ChannelType.PRIVATE, 'a|b', 0)).toEqual([]);
    expect(s.load(ChannelType.PRIVATE, 'missing', 5)).toEqual([]);
  });

  it('applies beforeTimestamp as an exclusive upper bound', () => {
    const s = store();
    for (const [i, id] of ['m1', 'm2', 'm3'].entries()) s.save(msgOf(id, i + 1));
    expect(s.load(ChannelType.PRIVATE, 'a|b', 10, 0).length).toBe(3); // 0 = no bound
    expect(s.load(ChannelType.PRIVATE, 'a|b', 10, 3).map((m) => m.messageId)).toEqual(['m2', 'm1']);
  });

  it('cleanup drops expired buckets and keeps partially fresh ones', () => {
    const s = store();
    s.save(msgOf('old', 100));
    s.save(ChatMessage.fromPartial({
      messageId: 'fresh',
      channelType: ChannelType.WORLD,
      channelId: 'world',
      timestamp: 500,
    }));
    s.cleanup(300); // private bucket becomes empty (deleted), world keeps one
    expect(s.load(ChannelType.PRIVATE, 'a|b', 10)).toEqual([]);
    expect(s.load(ChannelType.WORLD, 'world', 10).map((m) => m.messageId)).toEqual(['fresh']);
  });
});

describe('ChatPipeline inbound edges', () => {
  it('drops undecodable chat notify bodies before any delivery', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const seen: string[] = [];
      pipeline.addListener({ onMessageReceived: (m) => seen.push(m.messageId) });

      ws.serverFrame(MsgID.CHAT_MESSAGE_NOTIFY, 0, new Uint8Array([0xff]));
      expect(seen).toEqual([]); // dropped before store/listeners; raw subs still got the body

      ws.serverFrame(MsgID.CHAT_MESSAGE_NOTIFY, 0, chatMsg('m1', 'peer', 'hi', 1));
      expect(seen).toEqual(['m1']); // the link itself stays usable
    });
  });

  it('fans devices-presence notifies out; garbage bodies and empty lists are no-ops', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const seen: number[][] = [];
      pipeline.addListener({ onDevicesPresence: (devices) => seen.push(devices.map((d) => d.online ? 1 : 0)) });
      pipeline.addListener({
        onDevicesPresence: () => {
          throw new Error('bad listener');
        },
      });

      const devices = DevicesPresenceNotify.encode(DevicesPresenceNotify.fromPartial({
        devices: [
          { platform: 'ios', deviceId: 'd2', online: true, ts: 5 },
          { platform: 'pc', deviceId: 'd3', online: false, ts: 6 },
        ],
      })).finish();
      ws.serverFrame(MsgID.DEVICES_PRESENCE_NOTIFY, 0, devices);
      expect(seen).toEqual([[1, 0]]); // the throwing listener was contained

      ws.serverFrame(MsgID.DEVICES_PRESENCE_NOTIFY, 0, new Uint8Array([0xff])); // undecodable
      ws.serverFrame(MsgID.DEVICES_PRESENCE_NOTIFY, 0,
        DevicesPresenceNotify.encode(DevicesPresenceNotify.fromPartial({})).finish());
      expect(seen).toEqual([[1, 0]]); // garbage -> empty list -> early return both times
    });
  });

  it('fans group-member-alias notifies out; garbage bodies are no-ops', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const seen: Array<[string, string, string]> = [];
      pipeline.addListener({
        onGroupMemberAliasUpdated: (groupId, userId, alias) =>
          seen.push([groupId, userId, alias]),
      });
      pipeline.addListener({
        onGroupMemberAliasUpdated: () => {
          throw new Error('bad listener');
        },
      });

      ws.serverFrame(MsgID.GROUP_MEMBER_ALIAS_UPDATED_NOTIFY, 0,
        GroupMemberAliasUpdatedNotify.encode(GroupMemberAliasUpdatedNotify.fromPartial({
          groupId: 'g1',
          userId: 'u9',
          alias: '阿九',
        })).finish());
      expect(seen).toEqual([['g1', 'u9', '阿九']]); // the throwing listener was contained

      ws.serverFrame(MsgID.GROUP_MEMBER_ALIAS_UPDATED_NOTIFY, 0, new Uint8Array([0xff])); // undecodable
      expect(seen.length).toBe(1);
    });
  });

  it('fans group-mute notifies out; garbage bodies are no-ops', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const seen: Array<[string, string, number, string]> = [];
      pipeline.addListener({
        onGroupMemberMutedUpdated: (groupId, userId, mutedUntilTs, operatorId) =>
          seen.push([groupId, userId, mutedUntilTs, operatorId]),
      });
      pipeline.addListener({
        onGroupMemberMutedUpdated: () => {
          throw new Error('bad listener');
        },
      });

      ws.serverFrame(MsgID.GROUP_MEMBER_MUTED_NOTIFY, 0,
        GroupMemberMutedNotify.encode(GroupMemberMutedNotify.fromPartial({
          groupId: 'g1',
          userId: 'u9',
          mutedUntilTs: 1700000000000,
          operatorId: 'mod1',
        })).finish());
      expect(seen).toEqual([['g1', 'u9', 1700000000000, 'mod1']]); // thrower contained

      ws.serverFrame(MsgID.GROUP_MEMBER_MUTED_NOTIFY, 0, new Uint8Array([0xff])); // undecodable
      expect(seen.length).toBe(1);
    });
  });

  it('fans friend-online notifies out; garbage bodies are no-ops', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const seen: Array<[string, number, string]> = [];
      pipeline.addListener({
        onFriendOnline: (userId, status, statusMessage) => seen.push([userId, status, statusMessage]),
      });
      pipeline.addListener({
        onFriendOnline: () => {
          throw new Error('bad listener');
        },
      });

      ws.serverFrame(MsgID.FRIEND_ONLINE_NOTIFY, 0,
        PresenceNotify.encode(PresenceNotify.fromPartial({
          userId: 'u9',
          status: 1, // ONLINE
          statusMessage: '',
          timestamp: 1700000000000,
        })).finish());
      expect(seen).toEqual([['u9', 1, '']]); // thrower contained

      ws.serverFrame(MsgID.FRIEND_ONLINE_NOTIFY, 0, new Uint8Array([0xff])); // undecodable
      expect(seen.length).toBe(1);
    });
  });

  it('a throwing command handler declines like a miss', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const off = pipeline.registerCommand({
        name: 'boom',
        execute: () => {
          throw new Error('handler exploded');
        },
      });
      const before = ws.sent.length;
      await expect(
        pipeline.send({ channelType: ChannelType.PRIVATE, receiverId: 'p' }, '/boom now'),
      ).rejects.toMatchObject({ kind: 'blocked' });
      expect(ws.sent.length).toBe(before); // nothing hit the wire
      off();
    });
  });

  it('login response online devices fan onLoginDevices out', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const seen: string[][] = [];
      pipeline.addListener({ onLoginDevices: (devices) => seen.push(devices.map((d) => d.deviceId)) });
      pipeline.addListener({
        onLoginDevices: () => {
          throw new Error('bad listener');
        },
      });

      const pending = pipeline.login('u1');
      settle(ws, MsgID.LOGIN_RESP, LoginResponse.encode(LoginResponse.fromPartial({
        code: ErrorCode.OK,
        userId: 'u1',
        onlineDevices: [{ platform: 'web', deviceId: 'd9', online: true, ts: 1 }],
      })).finish());
      expect(await pending).toBe(ErrorCode.OK);
      expect(seen).toEqual([['d9']]); // throwing listener contained
    });
  });

  it('an undecodable kick body still fans onKicked with an empty reason', async () => {
    await makeHarness(async (_client, pipeline, ws) => {
      const reasons: Array<string | undefined> = [];
      pipeline.addListener({ onKicked: (reason) => reasons.push(reason) });

      ws.serverFrame(MsgID.KICK_NOTIFY, 0, new Uint8Array([0xff]));
      expect(reasons).toEqual(['']); // fromPartial fallback: kicked, reason unknown
    });
  });
});
