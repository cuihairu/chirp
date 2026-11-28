import { createContext, useContext } from 'react';
import { ChirpClient } from '@chirp/app-protocol/chirp_client';
import { asConnection, ChatApi, type ChatConnection } from './chat_api';
import { SocialApi } from './social_api';
import { PartyApi } from './party_api';
import { VoiceApi } from './voice_api';
import { createAuthStore, type AuthState } from '../state/auth_store';
import { createConversationStore, type ConversationState } from '../state/conversation_store';
import { createMessageStore, type MessageState } from '../state/message_store';
import { createTypingStore, type TypingState } from '../state/typing_store';
import { createPresenceStore, type PresenceState } from '../state/presence_store';
import { createFriendStore, type FriendState } from '../state/friend_store';
import { createPartyStore, type PartyState } from '../state/party_store';
import { createVoiceStore, type VoiceState } from '../state/voice_store';
import {
  createOnlineDevicesStore,
  type OnlineDevicesState,
} from '../state/online_devices_store';
import type { Store } from '../state/store';

/**
 * Desktop service graph: the main connection goes through the App plane edge
 * (the WS port of chirp_app_sdk_gateway); social / party / voice are degradable planes —
 * if any is absent or down the chat mainline continues as usual and the corresponding
 * feature surface is hidden (same topology semantics as web_companion; the device push
 * registration surface is a mobile-only semantic and is not wired up on desktop).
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
  auth: Store<AuthState>;
  conversations: Store<ConversationState>;
  messages: Store<MessageState>;
  typing: Store<TypingState>;
  presence: Store<PresenceState>;
  friends: Store<FriendState>;
  partyState: Store<PartyState>;
  voiceState: Store<VoiceState>;
  /** Multi-device presence: list of other online devices for this account (rides the main connection, no separate plane needed). */
  onlineDevices: Store<OnlineDevicesState>;
}

/** Server base address collected on the login page (host[:chatPort], default ports in PORTS). */
export const PORTS = {
  chat: 5201, // chirp_app_sdk_gateway WS
  social: 8001,
  party: 7501,
  voice: 9001,
} as const;

export function chatWsUrl(host: string): string {
  return `ws://${host.includes(':') ? host : `${host}:${PORTS.chat}`}`;
}

/** Experimental planes share the host with the main gateway, each on its conventional port (the port in host belongs to the gateway, so strip it). */
export function planeWsUrl(host: string, port: number): string {
  const hostname = host.split(':')[0] || '127.0.0.1';
  return `ws://${hostname}:${port}`;
}

export function createServices(
  options: {
    /** Server base address, e.g. `127.0.0.1:5201` or a bare host. */
    host?: string;
    url?: string;
    conn?: ChatConnection;
    socialUrl?: string;
    socialConn?: ChatConnection;
    partyUrl?: string;
    partyConn?: ChatConnection;
    voiceUrl?: string;
    voiceConn?: ChatConnection;
  } = {},
): Services {
  const host = options.host ?? '127.0.0.1:5201';
  const client: ChatConnection =
    options.conn ?? new ChirpClient({ url: options.url ?? chatWsUrl(host) });
  const auth = createAuthStore();
  const conversations = createConversationStore();
  const messages = createMessageStore();
  const typing = createTypingStore();
  const presence = createPresenceStore();
  const friends = createFriendStore();
  const partyState = createPartyStore();
  const voiceState = createVoiceStore();
  const onlineDevices = createOnlineDevicesStore();
  const api = new ChatApi({
    conn: asConnection(client),
    auth,
    conversations,
    messages,
    typing,
    onlineDevices,
  });

  // Same as web_companion: callers that pass an explicit conn (tests) default to chat-only;
  // real deployments bring up all three experimental planes by default, silently degrading each on failure.
  const socialConn: ChatConnection | null =
    options.socialConn ??
    (options.conn ? null : new ChirpClient({ url: options.socialUrl ?? planeWsUrl(host, PORTS.social) }));
  const socialApi = socialConn
    ? new SocialApi({ conn: asConnection(socialConn), auth, presence, friends })
    : null;
  const partyConn: ChatConnection | null =
    options.partyConn ??
    (options.conn ? null : new ChirpClient({ url: options.partyUrl ?? planeWsUrl(host, PORTS.party) }));
  const partyApi = partyConn
    ? new PartyApi({ conn: asConnection(partyConn), auth, party: partyState })
    : null;
  const voiceConn: ChatConnection | null =
    options.voiceConn ??
    (options.conn ? null : new ChirpClient({ url: options.voiceUrl ?? planeWsUrl(host, PORTS.voice) }));
  const voiceApi = voiceConn
    ? new VoiceApi({ conn: asConnection(voiceConn), auth, voice: voiceState })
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
    auth,
    conversations,
    messages,
    typing,
    presence,
    friends,
    partyState,
    voiceState,
    onlineDevices,
  };
}

const ServicesContext = createContext<Services | null>(null);
export const ServicesProvider = ServicesContext.Provider;

export function useServices(): Services {
  const services = useContext(ServicesContext);
  if (!services) throw new Error('ServicesProvider is missing from the tree');
  return services;
}
