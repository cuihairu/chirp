// P1 emoji/stickers: the system emoji set (16 built in). `[emoji:code]` in message
// text expands to the matching emoji character; unknown codes are kept verbatim
// (forward compatible, same fallback contract as sender_kind / quality / rarity). The input
// surface inserts emoji codes via the picker; the server passes them through as TEXT (no content-surface change, length/sensitive-word gates still apply).

export interface SystemEmoji {
  code: string;
  emoji: string;
}

export const SYSTEM_EMOJIS: SystemEmoji[] = [
  { code: 'smile', emoji: '😄' },
  { code: 'laugh', emoji: '😂' },
  { code: 'heart', emoji: '❤️' },
  { code: 'thumbsup', emoji: '👍' },
  { code: 'thumbsdown', emoji: '👎' },
  { code: 'clap', emoji: '👏' },
  { code: 'wave', emoji: '👋' },
  { code: 'ok', emoji: '🆗' },
  { code: 'cry', emoji: '😢' },
  { code: 'angry', emoji: '😠' },
  { code: 'surprise', emoji: '😲' },
  { code: 'cool', emoji: '😎' },
  { code: 'thinking', emoji: '🤔' },
  { code: 'fire', emoji: '🔥' },
  { code: 'star', emoji: '⭐' },
  { code: 'party', emoji: '🎉' },
];

const EMOJI_BY_CODE = new Map(SYSTEM_EMOJIS.map((e) => [e.code, e.emoji]));

const EMOJI_CODE_RE = /\[emoji:([a-z0-9_]+)\]/g;

export type TextSegment = { kind: 'text'; value: string } | { kind: 'emoji'; code: string; emoji: string };

/** Split message text into text / emoji-code segments; unknown codes stay text. */
export const expandEmojiCodes = (text: string): TextSegment[] => {
  const segments: TextSegment[] = [];
  let last = 0;
  for (const match of text.matchAll(EMOJI_CODE_RE)) {
    const emoji = EMOJI_BY_CODE.get(match[1]);
    if (!emoji) continue;
    const start = match.index ?? 0;
    if (start > last) segments.push({ kind: 'text', value: text.slice(last, start) });
    segments.push({ kind: 'emoji', code: match[1], emoji });
    last = start + match[0].length;
  }
  if (last < text.length) segments.push({ kind: 'text', value: text.slice(last) });
  return segments;
};
