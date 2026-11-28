// P1 rich text (game_chat_features P1 message processing): **bold** and
// *italic* markers in message text render as strong/em inside the bubble, the
// server passes them through as TEXT (content surface unchanged, length/sensitive-word
// gates still apply, same contract as the P1 emoji batch).
//
// Parsing is deliberately conservative: the left side of a delimiter must not be
// whitespace (the start of the string counts as a valid boundary), and the span must
// be non-empty and closed in a pair — otherwise the literal text is preserved. So bare
// asterisks/underscores in prose like "2 * 3 = 4" and "user_id" are not swallowed, and an
// unclosed "**bold" also shows verbatim; whitespace after the right delimiter does not
// matter (in Chinese prose markers more often hug the preceding character).
//
// Colors (VIP privilege) are out of this batch: the chat surface has no VIP entitlement
// data source (the same gap as the chat level gate); they land together with the
// entitlement surface once it exists.

export interface RichRun {
  text: string;
  bold: boolean;
  italic: boolean;
}

/** Opening markers, longest first so `**` wins over `*`. */
const MARKERS: Array<{ marker: string; bold: boolean; italic: boolean }> = [
  { marker: '**', bold: true, italic: false },
  { marker: '*', bold: false, italic: true },
];

/**
 * Split message text into styled runs. Unmatched markers stay literal: a
 * marker pair only forms a run when both sides sit on non-blitespace
 * boundaries and the span between them carries content.
 */
export const parseRichText = (text: string): RichRun[] => {
  const runs: RichRun[] = [];
  let buffer = '';
  let i = 0;

  const flush = (): void => {
    if (buffer) {
      runs.push({ text: buffer, bold: false, italic: false });
      buffer = '';
    }
  };

  while (i < text.length) {
    const marker = MARKERS.find((m) => text.startsWith(m.marker, i));
    if (!marker) {
      buffer += text[i];
      i += 1;
      continue;
    }
    const contentStart = i + marker.marker.length;
    const close = findClose(text, contentStart, marker.marker);
    if (close < 0 || !onBoundary(text, i - 1)) {
      // No closer with real content, or the marker hugs whitespace: it is
      // ordinary text (math, snake_case, a half-typed marker).
      buffer += marker.marker;
      i = contentStart;
      continue;
    }
    flush();
    runs.push({ text: text.slice(contentStart, close), bold: marker.bold, italic: marker.italic });
    i = close + marker.marker.length;
  }
  flush();
  return runs.length > 0 ? runs : [{ text, bold: false, italic: false }];
};

/**
 * Index of the closer for `marker` starting at `from`, or -1. The closer counts
 * only when the span it closes carries non-blank content — the "not glued to
 * whitespace" guard lives on the opening side, where it is what keeps
 * arithmetic like "2 * 3 * 4" out of the formatter.
 */
const findClose = (text: string, from: number, marker: string): number => {
  for (let i = from; i + marker.length <= text.length; i++) {
    if (!text.startsWith(marker, i)) continue;
    if (text.slice(from, i).trim() === '') continue;
    return i;
  }
  return -1;
};

/** A marker edge is valid at the string ends or next to non-whitespace. */
const onBoundary = (text: string, index: number): boolean => {
  if (index < 0 || index >= text.length) return true;
  return !/\s/.test(text[index]);
};