import { ChirpClient } from '@chirp/app-protocol/chirp_client';
import { asConnection, ChatApi, type ChatConnection } from './chat_api';
import { SocialApi } from './social_api';
import { PartyApi } from './party_api';
import { VoiceApi } from './voice_api';
import { DeviceApi } from './device_api';
import { GamePresenceApi } from './game_presence_api';
import { createAuthStore, type AuthState } from '../state/auth_store';
import { createConversationStore, type ConversationState } from '../state/conversation_store';
import { createMessageStore, type MessageState } from '../state/message_store';
import { createTypingStore, type TypingState } from '../state/typing_store';
import { createPresenceStore, type PresenceState } from '../state/presence_store';
import { createFriendStore, type FriendState } from '../state/friend_store';
import { createPartyStore, type PartyState } from '../state/party_store';
import { createVoiceStore, type VoiceState } from '../state/voice_store';
import { createDeviceStore, type DeviceState } from '../state/device_store';
import {
  createOnlineDevicesStore,
  type OnlineDevicesState,
} from '../state/online_devices_store';
import {
  createGamePresenceStore,
  type GamePresenceState,
} from '../state/game_presence_store';
import type { Store } from '../state/store';

/**
 * One object graph per app process: the chat websocket + stores + ChatApi,
 * plus the optional social / party / device planes (second/third/fourth
 * websockets) that are degradeable — when any is absent or down, chat works
 * and its features hide. Ported from apps/web_companion src/api/services.ts;
 * two mandatory platform injections:
 *  - wsFactory: the browser side uses the default global-WebSocket factory;
 *    Harmony has no such global, so the common/HarmonyWebSocket factory must
 *    be passed in (omitting it blows up at connect time);
 *  - deviceId: on web createAuthStore reads localStorage; on Harmony HostConfig
 *    preloads it and passes it in (semantics unchanged: stable per-install id,
 *    avoiding reconnect kicks between each other).
 * Likewise there is no same-origin default address (no window.location): all five
 * plane URLs are passed explicitly, assembled from HostConfig's server address.
 */
export interface Services {
  client: ChatConnection;
  api: ChatApi;
  /** Social-plane connection; null when social is not configured. */
  social: ChatConnection | null;
  /** null when social is not configured; goes inert when social is down. */
  socialApi: SocialApi | null;
  /** Party-plane connection; null when party is not configured. */
  party: ChatConnection | null;
  /** null when party is not configured; goes inert when party is down. */
  partyApi: PartyApi | null;
  /** Voice-plane connection; null when voice is not configured. */
  voice: ChatConnection | null;
  /** null when voice is not configured; goes inert when voice is down. */
  voiceApi: VoiceApi | null;
  /** Device-plane connection (app_gateway); null when not configured. */
  device: ChatConnection | null;
  /** null when the device plane is not configured; inert when it is down. */
  deviceApi: DeviceApi | null;
  /** Rides the same app_gateway socket as deviceApi; null without the edge. */
  gamePresenceApi: GamePresenceApi | null;
  auth: Store<AuthState>;
  conversations: Store<ConversationState>;
  messages: Store<MessageState>;
  typing: Store<TypingState>;
  presence: Store<PresenceState>;
  friends: Store<FriendState>;
  partyState: Store<PartyState>;
  voiceState: Store<VoiceState>;
  devices: Store<DeviceState>;
  /** Multi-device presence (P0): list of other online devices for this account. */
  onlineDevices: Store<OnlineDevicesState>;
  /** Game presence (P0): the switch and the currently effective game list. */
  gamePresence: Store<GamePresenceState>;
}

export interface CreateServicesOptions {
  /** WebSocket factory (required): Harmony supplies it via common/HarmonyWebSocket. */
  wsFactory: (url: string) => import('@chirp/app-protocol/chirp_client').WebSocketLike;
  /** Persisted per-install device id (required): preloaded by HostConfig. */
  deviceId: string;
  /** Device display name (required): derived by the platform layer from @ohos.deviceInfo. */
  deviceName: string;
  chatUrl: string;
  socialUrl?: string;
  partyUrl?: string;
  voiceUrl?: string;
  deviceUrl?: string;
  /** Send-side word-list pre-check switch (ProfilePage setting row, AppServices supplies the preference mirror read). */
  wordFilterEnabled?: () => boolean;
}

export function createServices(options: CreateServicesOptions): Services {
  const client: ChatConnection = new ChirpClient({
    url: options.chatUrl,
    wsFactory: options.wsFactory,
  });
  const auth = createAuthStore(options.deviceId);
  const conversations = createConversationStore();
  const messages = createMessageStore();
  const typing = createTypingStore();
  const presence = createPresenceStore();
  const friends = createFriendStore();
  const partyState = createPartyStore();
  const voiceState = createVoiceStore();
  const devices = createDeviceStore();
  const onlineDevices = createOnlineDevicesStore();
  const gamePresence = createGamePresenceStore();
  const api = new ChatApi({
    conn: asConnection(client),
    auth,
    conversations,
    messages,
    typing,
    onlineDevices,
    wordFilterEnabled: options.wordFilterEnabled,
  });

  // Same contract as web: each of the four auxiliary planes is only created when given an
  // explicit URL (there is no vite proxy backstop on device; when HostConfig only supplies a
  // server address, the auxiliary planes are either all assembled from it or all absent).
  const socialConn: ChatConnection | null = options.socialUrl
    ? new ChirpClient({ url: options.socialUrl, wsFactory: options.wsFactory })
    : null;
  const socialApi = socialConn
    ? new SocialApi({ conn: asConnection(socialConn), auth, presence, friends })
    : null;
  const partyConn: ChatConnection | null = options.partyUrl
    ? new ChirpClient({ url: options.partyUrl, wsFactory: options.wsFactory })
    : null;
  const partyApi = partyConn
    ? new PartyApi({ conn: asConnection(partyConn), auth, party: partyState })
    : null;
  const voiceConn: ChatConnection | null = options.voiceUrl
    ? new ChirpClient({ url: options.voiceUrl, wsFactory: options.wsFactory })
    : null;
  const voiceApi = voiceConn
    ? new VoiceApi({ conn: asConnection(voiceConn), auth, voice: voiceState })
    : null;
  const deviceConn: ChatConnection | null = options.deviceUrl
    ? new ChirpClient({ url: options.deviceUrl, wsFactory: options.wsFactory })
    : null;
  const deviceApi = deviceConn
    ? new DeviceApi({ conn: asConnection(deviceConn), auth, devices, deviceName: options.deviceName })
    : null;
  // Same app_gateway socket: the presence RPCs are the edge's other
  // self-service surface (player_id pinned server-side like the device RPCs).
  const gamePresenceApi = deviceConn
    ? new GamePresenceApi({ conn: asConnection(deviceConn), auth, presence: gamePresence })
    : null;

  return {
    client,
    api,
    social: socialConn,
    socialApi,
    party: partyConn,
    partyApi,
    voice: voiceConn,
    voiceApi,
    device: deviceConn,
    deviceApi,
    gamePresenceApi,
    auth,
    conversations,
    messages,
    typing,
    presence,
    friends,
    partyState,
    voiceState,
    devices,
    onlineDevices,
    gamePresence,
  };
}

/** The single entry that assembles the five plane URLs from a server base address (e.g. ws://192.168.1.5:8080). */
export function planeUrls(base: string): {
  chatUrl: string;
  socialUrl: string;
  partyUrl: string;
  voiceUrl: string;
  deviceUrl: string;
} {
  const trimmed = base.replace(/\/+$/, '');
  return {
    chatUrl: `${trimmed}/ws/chat`,
    socialUrl: `${trimmed}/ws/social`,
    partyUrl: `${trimmed}/ws/party`,
    voiceUrl: `${trimmed}/ws/voice`,
    deviceUrl: `${trimmed}/ws/device`,
  };
}
