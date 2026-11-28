import preferences from '@ohos.data.preferences';
import type common from '@ohos.app.ability.common';

/**
 * Push settings (the three switches on the notification center's push-settings
 * card): all three are purely local preferences and add no protocol capability.
 * The decision surface is the same one that suppresses message notifications —
 * Notify.ts checks these three only after shouldNotifyFor (the same check as on
 * web) passes, so the decision logic is split into pure functions for easy audit.
 * Persistence uses @ohos.data.preferences, the same toolchain as HostConfig
 * (isolated per install). Defaults match
 * design/prototypes/mobile/04-notifications.html: system push on, do-not-disturb
 * on (23:30–08:00), friends-and-group-mentions-only off.
 */
const PREFERENCES_NAME = 'chirp_notify';
const KEY_SYSTEM_PUSH = 'system_push';
const KEY_DND = 'dnd';
const KEY_MENTION_ONLY = 'mention_only';

/** Do-not-disturb window (absolute minutes of a day): start > end means the night interval spans midnight. */
export const DND_START_MIN = 23 * 60 + 30;
export const DND_END_MIN = 8 * 60;

export interface NotifySettings {
  /** System-notification master switch (lands as @ohos.notification enable/disable). */
  systemPush: boolean;
  /** Stay silent inside the do-not-disturb interval. */
  dnd: boolean;
  /** Notify only for DMs from friends and @mentions in groups (DMs always notify). */
  mentionOnly: boolean;
}

export const DEFAULT_NOTIFY_SETTINGS: NotifySettings = {
  systemPush: true,
  dnd: true,
  mentionOnly: false,
};

let cached: NotifySettings = { ...DEFAULT_NOTIFY_SETTINGS };

/** In-memory mirror: the notification callback is a synchronous path and cannot wait for a preferences round trip. */
export function notifySettingsCache(): NotifySettings {
  return cached;
}

/** Shared by page writes and preload: updates the in-memory mirror. */
export function setNotifySettingsCache(settings: NotifySettings): void {
  cached = settings;
}

export async function loadNotifySettings(context: common.UIAbilityContext): Promise<NotifySettings> {
  const store = await preferences.getPreferences(context, PREFERENCES_NAME);
  const next: NotifySettings = {
    systemPush: (await store.get(KEY_SYSTEM_PUSH, DEFAULT_NOTIFY_SETTINGS.systemPush)) as boolean,
    dnd: (await store.get(KEY_DND, DEFAULT_NOTIFY_SETTINGS.dnd)) as boolean,
    mentionOnly: (await store.get(KEY_MENTION_ONLY, DEFAULT_NOTIFY_SETTINGS.mentionOnly)) as boolean,
  };
  cached = next;
  return next;
}

export async function saveNotifySettings(
  context: common.UIAbilityContext,
  settings: NotifySettings,
): Promise<void> {
  const store = await preferences.getPreferences(context, PREFERENCES_NAME);
  await store.put(KEY_SYSTEM_PUSH, settings.systemPush);
  await store.put(KEY_DND, settings.dnd);
  await store.put(KEY_MENTION_ONLY, settings.mentionOnly);
  await store.flush();
  cached = settings;
}

/** Whether the time falls in the do-not-disturb window (midnight-spanning interval: when start > end the night is two segments). */
export function inDndRange(settings: NotifySettings, date = new Date()): boolean {
  if (!settings.dnd) return false;
  const minutes = date.getHours() * 60 + date.getMinutes();
  if (DND_START_MIN > DND_END_MIN) {
    return minutes >= DND_START_MIN || minutes < DND_END_MIN;
  }
  return minutes >= DND_START_MIN && minutes < DND_END_MIN;
}

/** @mention check: `@userId` must be followed by a non-identifier character or end of string, so @bob does not match @bob2. */
export function isMentioned(content: string, userId: string): boolean {
  if (userId === '') return false;
  const needle = `@${userId}`;
  let idx = content.indexOf(needle);
  while (idx !== -1) {
    const ch = content.charAt(idx + needle.length);
    if (ch === '' || !/[A-Za-z0-9_]/.test(ch)) return true;
    idx = content.indexOf(needle, idx + needle.length);
  }
  return false;
}

/**
 * Local-preference suppression decision for notifications (the second gate after
 * shouldNotifyFor): master switch off, inside the do-not-disturb interval, or
 * mentions-only with a group message that does not @mention the user. Pure
 * function, so each rule can be verified one by one on a real device.
 */
export function settingsSuppress(
  settings: NotifySettings,
  params: { groupChannel: boolean; content: string; selfUserId: string },
): boolean {
  if (!settings.systemPush) return true;
  if (inDndRange(settings)) return true;
  if (settings.mentionOnly && params.groupChannel && !isMentioned(params.content, params.selfUserId)) {
    return true;
  }
  return false;
}
