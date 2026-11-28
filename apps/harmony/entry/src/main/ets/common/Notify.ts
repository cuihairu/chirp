import notification from '@ohos.notification';
import type common from '@ohos.app.ability.common';
import { shouldNotifyFor } from '../code/api/desktop_notify';
import {
  notifySettingsCache,
  setNotifySettingsCache,
  settingsSuppress,
  type NotifySettings,
} from './NotifySettings';

/**
 * Message notification wiring: request permission once (after a successful login,
 * when it is perceptible to the user), and pop up notifications for messages
 * received in the background or outside the current conversation. The decision
 * surface shares its source with the web side (shouldNotifyFor), then local push
 * settings are applied (NotifySettings: master switch / do-not-disturb / mentions only).
 */
let context: common.UIAbilityContext | null = null;
let permissionRequested = false;
let systemPushApplied: boolean | null = null;

export function bindNotifyContext(ctx: common.UIAbilityContext): void {
  context = ctx;
}

/** Request notification permission after login succeeds (if the user declines, degrade silently: in-app display only). */
export async function ensureNotificationPermission(): Promise<void> {
  if (permissionRequested || !context) return;
  permissionRequested = true;
  try {
    await notification.requestEnableNotification(context);
  } catch {
    // Denied/unsupported: no system notifications; chat is unaffected.
  }
}

export async function showChatNotification(params: {
  title: string;
  content: string;
}): Promise<void> {
  if (!context) return;
  const request: notification.NotificationRequest = {
    id: nextId(),
    content: {
      notificationContentType: notification.ContentType.NOTIFICATION_CONTENT_BASIC_TEXT,
      normal: { title: params.title, text: params.content, additionalText: '' },
    },
  };
  try {
    await notification.publish(request);
  } catch {
    // Notification failures are non-fatal: the chat surface is unaffected.
  }
}

/** Persist the system-notification master switch; skip calls that repeat the last value to avoid an API call on every notification. */
export function applySystemPush(on: boolean): void {
  if (!context || on === systemPushApplied) return;
  systemPushApplied = on;
  void (on ? notification.enableNotification(context) : notification.disableNotification(context)).catch(() => {
    // Persistence failures are non-fatal: the in-memory mirror still reflects the user choice; retry on the next notification.
  });
}

/** Write entry for the push-settings card: update the in-memory mirror + persist the system notification switch. */
export function applyNotifySettings(settings: NotifySettings): void {
  setNotifySettingsCache(settings);
  applySystemPush(settings.systemPush);
}

/**
 * Filter callback for api.onMessage: pop up only in the background or outside the
 * current conversation (same as web — messages in the foreground current
 * conversation are already on screen, no need to nag twice), then apply local push
 * settings.
 */
export function notifyIfUnattended(params: {
  foreground: boolean;
  activeChannelKey: string | null;
  titleForChannel: string;
  fromUserId: string;
  content: string;
  channelKey: string;
  /** Only group channels are subject to the friends-and-mentions-only restriction (DMs always notify). */
  groupChannel: boolean;
  selfUserId: string;
}): void {
  const allowed = shouldNotifyFor(!params.foreground, params.activeChannelKey ?? undefined, {
    channel: { key: params.channelKey },
  });
  if (!allowed) return;
  const settings = notifySettingsCache();
  if (
    settingsSuppress(settings, {
      groupChannel: params.groupChannel,
      content: params.content,
      selfUserId: params.selfUserId,
    })
  ) {
    return;
  }
  void showChatNotification({ title: params.titleForChannel, content: `${params.fromUserId}: ${params.content}` });
}

let notifyId = 1000;
function nextId(): number {
  notifyId += 1;
  return notifyId;
}
