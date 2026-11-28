import { useEffect } from 'react';
import { Box, Typography } from '@mui/material';

export interface MarqueeStripProps {
  content: string;
  ttlSeconds: number;
  onExpire: () => void;
}

/**
 * Marquee (P0 message display): messages with PRIORITY_URGENT + ttl_seconds > 0
 * scroll across the top of the window; only one shows at a time and a new one
 * replaces the old (parent's single-slot state swaps props directly). It
 * self-collapses when the ttl expires.
 */
export default function MarqueeStrip({ content, ttlSeconds, onExpire }: MarqueeStripProps) {
  useEffect(() => {
    const timer = setTimeout(onExpire, ttlSeconds * 1000);
    return () => clearTimeout(timer);
  }, [content, ttlSeconds, onExpire]);
  return (
    <Box
      data-testid="marquee-strip"
      sx={{ py: 1, bgcolor: 'warning.light', color: 'text.primary', overflow: 'hidden' }}
    >
      <Typography
        variant="body2"
        sx={{
          fontWeight: 600,
          whiteSpace: 'nowrap',
          display: 'inline-block',
          pl: '100%',
          animation: 'chirp-marquee 18s linear infinite',
          '@keyframes chirp-marquee': {
            '0%': { transform: 'translateX(0)' },
            '100%': { transform: 'translateX(-100%)' },
          },
          // WCAG 2.2.2: moving content that persists over 5 seconds needs a
          // static option. With motion off, the copy displays in full as-is
          // (pl:100% also removed, or the content would stop out of view).
          '@media (prefers-reduced-motion: reduce)': {
            animation: 'none',
            paddingLeft: 0,
          },
        }}
      >
        {content}
      </Typography>
    </Box>
  );
}