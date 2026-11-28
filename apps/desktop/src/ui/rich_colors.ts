// Quality/rarity color scale shared by P0 item links and P1 achievement shares:
// white(common)/green(uncommon)/blue(rare)/purple(epic)/orange(legendary). White quality
// renders as grayish-white on light backgrounds (readability adaptation); unknown
// out-of-enum values fall back to common (forward compatible, same contract as the
// sender_kind fallback). Deliberately kept identical in text to web_companion's
// components/rich_colors.ts (the two apps do not share UI code; a change in one must
// be mirrored in the other).
export const QUALITY_COLORS: Record<number, string> = {
  0: '#9e9e9e',
  1: '#4caf50',
  2: '#2196f3',
  3: '#9c27b0',
  4: '#ff9800',
};

export const qualityColorOf = (quality: number): string =>
  QUALITY_COLORS[quality] ?? QUALITY_COLORS[0];

export const RARITY_COLORS: Record<number, string> = {
  0: '#9e9e9e',
  1: '#4caf50',
  2: '#2196f3',
  3: '#9c27b0',
  4: '#ff9800',
};

export const rarityColorOf = (rarity: number): string => RARITY_COLORS[rarity] ?? RARITY_COLORS[0];
