import preferences from '@ohos.data.preferences';
import type common from '@ohos.app.ability.common';

/**
 * Chat lexicon-filter switch (a ProfilePage settings-card row): a purely local
 * preference that adds no protocol capability. On = the send-side local pre-check
 * is active (WordFilterSync.onBeforeSend: REPLACE rewrites in place, REJECT
 * blocks), the same contract as the three SDK platforms; off = skip the local
 * pre-check (lexicon sync continues, and turning it back on takes effect
 * immediately — the lexicon is still fresh). Persistence uses
 * @ohos.data.preferences, the same toolchain as NotifySettings (isolated per
 * install). Defaults to on, matching the toggle-on state in
 * design/prototypes/mobile/05-profile.html.
 */
const PREFERENCES_NAME = 'chirp_wordfilter';
const KEY_ENABLED = 'enabled';

const DEFAULT_ENABLED = true;

let cached = DEFAULT_ENABLED;

/** In-memory mirror: the ChatApi send path is a synchronous decision and cannot wait for a preferences round trip. */
export function wordFilterEnabledCache(): boolean {
  return cached;
}

/** Shared by page writes and preload: updates the in-memory mirror. */
export function setWordFilterEnabledCache(enabled: boolean): void {
  cached = enabled;
}

export async function loadWordFilterSettings(context: common.UIAbilityContext): Promise<boolean> {
  const store = await preferences.getPreferences(context, PREFERENCES_NAME);
  cached = (await store.get(KEY_ENABLED, DEFAULT_ENABLED)) as boolean;
  return cached;
}

export async function saveWordFilterEnabled(
  context: common.UIAbilityContext,
  enabled: boolean,
): Promise<void> {
  const store = await preferences.getPreferences(context, PREFERENCES_NAME);
  await store.put(KEY_ENABLED, enabled);
  await store.flush();
  cached = enabled;
}
