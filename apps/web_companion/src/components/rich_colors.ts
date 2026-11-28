// Quality/rarity color scale shared by P0 item links and P1 achievement shares:
// white (common) / green (uncommon) / blue (rare) / purple (epic) / orange (legendary).
// White renders as gray-white on light backgrounds (readability adaptation); out-of-enum unknown values fall back to common
// (forward compatible, same contract as the sender_kind fallback). Deliberately kept identical to the desktop ui/rich_colors.ts (no shared UI code; change one, sync the other).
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
