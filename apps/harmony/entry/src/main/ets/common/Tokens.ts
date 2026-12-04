/**
 * Single source of truth for design tokens: mapped item by item from the CSS
 * variable table in design/prototypes/mobile/chirp.css (near-black background +
 * indigo accent + pill buttons + round avatars). ArkUI has no CSS custom
 * properties, so everything converges into these constants; pages reference only
 * this table and stop scattering hardcoded color values.
 */

export const C = {
  /** Page background */
  bg: '#0f1115',
  /** Card / list-row background */
  surface: '#161923',
  /** Input boxes, secondary surfaces */
  surface2: '#1c2030',
  /** Floating / selected surfaces */
  surface3: '#232840',
  border: '#2a3046',
  borderSoft: '#222741',
  text: '#f3f4f6',
  text2: '#9ca3af',
  text3: '#6b7280',
  accent: '#6366f1',
  accentStrong: '#4f46e5',
  /** Accent text (links inside bubbles, button copy) */
  accentSoft: '#a5b4fc',
  /** Muted accent background (badges, selected chips) */
  accentDim: 'rgba(99,102,241,0.14)',
  /** Text on accent fills (selected segments, unread badge): same white the
   * desktop/web pin as primary contrastText. */
  contrastText: '#ffffff',
  online: '#34d399',
  danger: '#f87171',
  warn: '#fbbf24',
  /** Muted warn background (restricted-state chips: mute/deafen), the mockup .chip.warn tint. */
  warnDim: 'rgba(251,191,36,0.12)',
} as const;

/** Corner radii: cards 16 / rows and inputs 12 / pills 999 / bubbles 18 (tail 6) */
export const R = {
  card: 16,
  row: 12,
  pill: 999,
  bubble: 18,
  bubbleTail: 6,
} as const;

/** Sizes: top bar 56 / bottom tabs 64 / avatars in three tiers */
export const S = {
  topbar: 56,
  tabbar: 64,
  avatarLg: 72,
  avatarMd: 44,
  avatarSm: 32,
} as const;

/** Same source and same ordering as apps/web_companion quick_reactions.ts. */
export const QUICK_REACTIONS: string[] = ['👍', '❤️', '😂', '😮', '😢', '😡', '🎉', '👀'];

/**
 * Avatar background color: picked stably by hashing the name (the same look as the
 * web side's hue-hashed avatars; ArkUI has no hsl() string support, so it is
 * converted to hex here).
 */
export function avatarColor(name: string): string {
  let hash = 0;
  for (let i = 0; i < name.length; i++) {
    hash = (hash * 31 + name.charCodeAt(i)) >>> 0;
  }
  const hue = hash % 360;
  return hslToHex(hue, 0.42, 0.46);
}

function hslToHex(h: number, s: number, l: number): string {
  const c = (1 - Math.abs(2 * l - 1)) * s;
  const hp = h / 60;
  const x = c * (1 - Math.abs((hp % 2) - 1));
  let rgb: number[];
  if (hp < 1) rgb = [c, x, 0];
  else if (hp < 2) rgb = [x, c, 0];
  else if (hp < 3) rgb = [0, c, x];
  else if (hp < 4) rgb = [0, x, c];
  else if (hp < 5) rgb = [x, 0, c];
  else rgb = [c, 0, x];
  const m = l - c / 2;
  const hex = rgb
    .map((v) => Math.round((v + m) * 255)
      .toString(16)
      .padStart(2, '0'));
  return `#${hex[0]}${hex[1]}${hex[2]}`;
}

/** First character of the name (avatar placeholder); an empty name falls back to a question mark. */
export function avatarInitial(name: string): string {
  return name.length > 0 ? name.charAt(0).toUpperCase() : '？';
}

/** HH:MM (local timezone); for inline list/bubble display of historical timestamps. */
export function hhmm(ts: number): string {
  const d = new Date(ts);
  const p = (n: number): string => (n < 10 ? `0${n}` : `${n}`);
  return `${p(d.getHours())}:${p(d.getMinutes())}`;
}

/**
 * Conversation-list tail time: HH:MM for today, MM-DD for earlier.
 * (The web side uses MUI relative time; mobile collapses to two states to avoid a
 * third-party dependency.)
 */
export function conversationTime(ts: number | undefined): string {
  if (!ts) return '';
  const d = new Date(ts);
  const now = new Date();
  if (d.getFullYear() === now.getFullYear() && d.getMonth() === now.getMonth() && d.getDate() === now.getDate()) {
    return hhmm(ts);
  }
  const p = (n: number): string => (n < 10 ? `0${n}` : `${n}`);
  return `${p(d.getMonth() + 1)}-${p(d.getDate())}`;
}

/** Route-argument container: router.pushUrl's params carry a class instance and getParams restores it. */
export class ChatRouteParams {
  /** Conversation key ('p:a|b' / 'g:<id>'). */
  key: string = '';
}

export class GroupRouteParams {
  /** Group id; empty string = list/create mode. */
  groupId: string = '';
}

/** Group-creation TTL tiers (07 draft, CHIRP-UX-001 §6 verdict: three tiers + permanent). */
export class TtlTier {
  label: string;
  seconds: number;

  constructor(label: string, seconds: number) {
    this.label = label;
    this.seconds = seconds;
  }
}
