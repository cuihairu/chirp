import preferences from '@ohos.data.preferences';
import util from '@ohos.util';
import deviceInfo from '@ohos.deviceInfo';
import type common from '@ohos.app.ability.common';

/**
 * Platform persistence (@ohos.data.preferences): server address + per-install device id.
 * Mirrors the two keys in web localStorage — baseUrl corresponds to HostPage's server
 * address, device_id to createAuthStore's localStorage device id (same contract: a
 * stable id per install so reconnects don't kick each other). Login state is not
 * persisted (stores are in-memory mirrors, matching web refresh semantics).
 */
const PREFERENCES_NAME = 'chirp_host';
const KEY_BASE_URL = 'base_url';
const KEY_DEVICE_ID = 'device_id';

export interface HostConfigData {
  baseUrl: string;
  deviceId: string;
  deviceName: string;
}

let cached: HostConfigData | null = null;

/** Preload (called by prewarm after EntryAbility onCreate); idempotent. */
export async function loadHostConfig(context: common.UIAbilityContext): Promise<HostConfigData> {
  if (cached) return cached;
  const store = await preferences.getPreferences(context, PREFERENCES_NAME);
  const baseUrl = (await store.get(KEY_BASE_URL, '')) as string;
  let deviceId = (await store.get(KEY_DEVICE_ID, '')) as string;
  if (!deviceId) {
    // Generated once per install and persisted immediately (stable identity for reconnect/takeover checks).
    deviceId = util.generateRandomUUID(true);
    await store.put(KEY_DEVICE_ID, deviceId);
    await store.flush();
  }
  cached = { baseUrl, deviceId, deviceName: resolveDeviceName() };
  return cached;
}

/** HostPage saves the server address; empty string = not configured. */
export async function saveBaseUrl(context: common.UIAbilityContext, baseUrl: string): Promise<void> {
  const store = await preferences.getPreferences(context, PREFERENCES_NAME);
  await store.put(KEY_BASE_URL, baseUrl.trim());
  await store.flush();
  if (cached) cached.baseUrl = baseUrl.trim();
}

export function cachedHostConfig(): HostConfigData | null {
  return cached;
}

/**
 * Device display name: the web side derives it from navigator.userAgent; HarmonyOS
 * uses productModel. Feeds the device_name display surface of DeviceApi.registerSelf
 * (not the identity surface — identity is the persisted device_id).
 */
function resolveDeviceName(): string {
  return `HarmonyOS ${deviceInfo.productModel}`;
}

/** Server address validation: must be a ws:// or wss:// base (the five planes append /ws/* to it). */
export function isValidBaseUrl(baseUrl: string): boolean {
  return /^wss?:\/\/.+$/.test(baseUrl.trim());
}
