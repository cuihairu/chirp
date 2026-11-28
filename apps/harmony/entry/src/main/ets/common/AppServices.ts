import type common from '@ohos.app.ability.common';
import { PresenceStatus } from '@chirp/proto/social';
import { planeUrls, createServices, type Services } from '../code/api/services';
import type { WebSocketLike } from '@chirp/app-protocol/chirp_client';
import { HarmonyWebSocket } from './HarmonyWebSocket';
import { installHarmonyGzipDecompressor } from './HarmonyGzip';
import {
  cachedHostConfig,
  loadHostConfig,
  saveBaseUrl,
  type HostConfigData,
} from './HostConfig';
import {
  bindNotifyContext,
  ensureNotificationPermission,
  notifyIfUnattended,
  applyNotifySettings,
} from './Notify';
import {
  loadNotifySettings,
  saveNotifySettings,
  DEFAULT_NOTIFY_SETTINGS,
  type NotifySettings,
} from './NotifySettings';
import {
  loadWordFilterSettings,
  saveWordFilterEnabled,
  wordFilterEnabledCache,
  setWordFilterEnabledCache,
} from './WordFilterSettings';

/**
 * App-level singleton (the service surface shared by EntryAbility and every page): assembles
 * the five connections + stores + APIs, and manages the server address, login orchestration
 * and lifecycle. EntryAbility contract: bindContext / prewarm / setForeground / shutdown;
 * page contract: configure / loginAll / logoutAll / services / configured.
 */
class AppServices {
  private context: common.UIAbilityContext | null = null;
  private servicesRef: Services | null = null;
  private prewarmPromise: Promise<HostConfigData> | null = null;
  private notifySettingsRef: NotifySettings | null = null;
  private foreground = true;
  private unsubs: Array<() => void> = [];

  /** EntryAbility.onCreate: bind the context first (preferences/deviceInfo need it). */
  bindContext(context: common.UIAbilityContext): void {
    this.context = context;
    bindNotifyContext(context);
  }

  /**
   * Preload HostConfig (idempotent): persists deviceId, derives deviceName; on a cold start
   * that carries a saved address it also rebuilds the service surface — configure is only
   * triggered by HostPage, after a restart the guard page goes straight to the login page,
   * and loginAll needs a ready connection surface or it always returns 1.
   */
  prewarm(): Promise<HostConfigData> {
    if (!this.prewarmPromise) {
      this.prewarmPromise = this.prewarmAndBuild();
    }
    return this.prewarmPromise;
  }

  private async prewarmAndBuild(): Promise<HostConfigData> {
    const config = await loadHostConfig(this.requireContext());
    if (config.baseUrl !== '' && this.servicesRef === null) {
      this.servicesRef = this.buildServices(config);
      void this.loadNotifySettings();
      void this.loadWordFilterSettings();
    }
    return config;
  }

  get configured(): boolean {
    return (cachedHostConfig()?.baseUrl ?? '') !== '' || this.servicesRef !== null;
  }

  get services(): Services | null {
    return this.servicesRef;
  }

  get isForeground(): boolean {
    return this.foreground;
  }

  /** Ready semantics for the guard page: once prewarm completes, login and configuration state can be determined. */
  ready(): Promise<HostConfigData> {
    return this.prewarm();
  }

  get loggedInUser(): string | null {
    return this.servicesRef?.auth.get().userId ?? null;
  }

  /** Currently open conversation (shared by notification filtering and the unread exemption). */
  private activeChannelKey: string | null = null;

  setActiveChannel(key: string | null): void {
    this.activeChannelKey = key;
  }

  get activeChannel(): string | null {
    return this.activeChannelKey;
  }

  setForeground(value: boolean): void {
    this.foreground = value;
  }

  /** HostPage: save and rebuild the service surface at the new address (tear down old connections first). */
  async configure(baseUrl: string): Promise<void> {
    const ctx = this.requireContext();
    await saveBaseUrl(ctx, baseUrl);
    this.teardownServices();
    const config = await this.prewarm();
    this.servicesRef = this.buildServices(config);
    void this.loadNotifySettings();
    void this.loadWordFilterSettings();
  }

  private buildServices(config: HostConfigData): Services {
    return createServices({
      wsFactory: wsFactory,
      deviceId: config.deviceId,
      deviceName: config.deviceName,
      ...planeUrls(config.baseUrl),
      // The code/ layer is framework-free: inject the preference mirror read as a getter.
      wordFilterEnabled: () => wordFilterEnabledCache(),
    });
  }

  /** Push preferences (read/write from the notification center settings card): an in-memory mirror synced to Notify.ts's decision surface. */
  get notifySettings(): NotifySettings | null {
    return this.notifySettingsRef;
  }

  /** Preload push preferences from preferences and apply the system notification switch; on failure take the defaults. */
  async loadNotifySettings(): Promise<NotifySettings> {
    try {
      const ctx = this.requireContext();
      const settings = await loadNotifySettings(ctx);
      this.notifySettingsRef = settings;
      applyNotifySettings(settings);
      return settings;
    } catch {
      this.notifySettingsRef = DEFAULT_NOTIFY_SETTINGS;
      applyNotifySettings(DEFAULT_NOTIFY_SETTINGS);
      return DEFAULT_NOTIFY_SETTINGS;
    }
  }

  /** Settings-card write: persist + update the in-memory mirror + apply the system notification switch. */
  async setNotifySettings(settings: NotifySettings): Promise<void> {
    const ctx = this.requireContext();
    await saveNotifySettings(ctx, settings);
    applyNotifySettings(settings);
    this.notifySettingsRef = settings;
  }

  /** Word filter switch (read/write from the ProfilePage settings card): reads go through the in-memory mirror (synchronous path). */
  get wordFilterEnabled(): boolean {
    return wordFilterEnabledCache();
  }

  /** Preload the word filter switch from preferences; on failure take the default (on). */
  async loadWordFilterSettings(): Promise<boolean> {
    try {
      return await loadWordFilterSettings(this.requireContext());
    } catch {
      setWordFilterEnabledCache(true);
      return true;
    }
  }

  /** Settings-card write: persist + update the in-memory mirror (takes effect on ChatApi's next send). */
  async setWordFilterEnabled(enabled: boolean): Promise<void> {
    const ctx = this.requireContext();
    await saveWordFilterEnabled(ctx, enabled);
  }

  /**
   * LoginPage: chat main login (failures return the error code); on success the four
   * auxiliary planes log in in parallel best-effort (if any fails chat continues and
   * its feature surfaces hide individually), then notification permission is requested
   * and message notifications are wired up.
   */
  async loginAll(userId: string): Promise<number> {
    const services = this.servicesRef;
    if (!services) {
      // Theoretically unreachable (the guard page guarantees configure first); return an internal error.
      return 1;
    }
    const code = await services.api.login(userId);
    if (code !== 0) return code;
    // After a successful login, preload push preferences (in step with requesting notification
    // permission); failures fall back to defaults and do not block.
    void this.loadNotifySettings();
    this.wireNotifications();
    void ensureNotificationPermission();

    const planeLogins: Array<Promise<void>> = [];
    if (services.socialApi) {
      planeLogins.push(
        services.socialApi
          .login(userId)
          .then((ok) => {
            if (ok) void services.socialApi?.setPresence(PresenceStatus.ONLINE);
          })
          .catch(() => {}),
      );
    }
    if (services.partyApi) planeLogins.push(services.partyApi.login(userId).catch(() => {}));
    if (services.voiceApi) planeLogins.push(services.voiceApi.login(userId).catch(() => {}));
    if (services.deviceApi) planeLogins.push(services.deviceApi.login(userId).catch(() => {}));
    if (services.gamePresenceApi) {
      planeLogins.push(services.gamePresenceApi.onLoggedIn().catch(() => {}));
    }
    void Promise.all(planeLogins).catch(() => {});
    return 0;
  }

  /** Log out of all planes (aligned with the web side's signOut). */
  async logoutAll(): Promise<void> {
    const services = this.servicesRef;
    if (!services) return;
    services.socialApi?.logout();
    services.partyApi?.logout();
    services.voiceApi?.logout();
    services.gamePresenceApi?.logout();
    // Logging out of the device plane only disconnects + hides the panel; failure does not block the main flow.
    try {
      services.deviceApi?.logout();
    } catch {
      // ignore
    }
    await services.api.logout();
    this.detachNotifications();
  }

  /** EntryAbility.onDestroy: disconnect everything. */
  shutdown(): void {
    this.detachNotifications();
    this.teardownServices();
    this.prewarmPromise = null;
  }

  private teardownServices(): void {
    const services = this.servicesRef;
    if (!services) return;
    this.detachNotifications();
    services.socialApi?.logout();
    services.partyApi?.logout();
    services.voiceApi?.logout();
    services.api.stop();
    services.client.disconnect();
    services.social?.disconnect();
    services.party?.disconnect();
    services.voice?.disconnect();
    services.device?.disconnect();
    this.servicesRef = null;
  }

  private wireNotifications(): void {
    const services = this.servicesRef;
    if (!services) return;
    this.detachNotifications();
    this.unsubs = [
      services.api.onMessage((message) => {
        const title =
          message.channel.kind === 'group'
            ? `${conversationTitle(message.channel.key)} · ${message.fromUserId}`
            : message.fromUserId;
        notifyIfUnattended({
          foreground: this.foreground,
          activeChannelKey: this.activeChannelKey,
          titleForChannel: title,
          fromUserId: message.fromUserId,
          content: message.content,
          channelKey: message.channel.key,
          groupChannel: message.channel.kind === 'group',
          selfUserId: services.auth.get().userId ?? '',
        });
      }),
    ];
  }

  private detachNotifications(): void {
    for (const off of this.unsubs) off();
    this.unsubs = [];
  }

  private requireContext(): common.UIAbilityContext {
    if (!this.context) {
      // EntryAbility.onCreate precedes all page lifecycles; missing bind is a programming error.
      throw new Error('AppServices: context not bound');
    }
    return this.context;
  }
}

function conversationTitle(channelKey: string): string {
  const conversations = appServices.servicesRef?.conversations.get().conversations ?? [];
  const found = conversations.find((c) => c.key === channelKey);
  if (found) return found.title;
  return channelKey.startsWith('g:') ? channelKey.slice(2) : channelKey;
}

/** Harmony WebSocket factory: the required injection point for createServices. */
const wsFactory = (url: string): WebSocketLike => new HarmonyWebSocket(url);

// ArkTS has no DecompressionStream: the platform gzip decompressor (@ohos.zlib) is installed into
// the shared protocol core's injection seam, and the history read-back unwrap hook goes through
// the shared msg_map as usual. Login does not yet declare supports_gzip, and the server always
// sends plaintext to sessions that did not declare it, so this injection is currently an
// unverified preparation surface.
installHarmonyGzipDecompressor();

export const appServices = new AppServices();
