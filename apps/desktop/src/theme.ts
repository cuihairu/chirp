import { createTheme } from '@mui/material/styles';

// Desktop chat app dark theme (CHIRP-UX-001 §4.4): primary teal-green → indigo
// (codifying the desktop prototype's existing verdict), same palette as mobile/harmony.
// The desktop layout is preserved; only color/type scale/radius/button language align.
export const theme = createTheme({
  palette: {
    mode: 'dark',
    // contrastText explicitly pins the text color on the primary background: white text on
    // indigo #6366f1 has ≥4.5:1 contrast (own-bubble text follows via primary.contrastText).
    primary: { main: '#6366f1', contrastText: '#ffffff' },
    secondary: { main: '#a5b4fc' },
    background: { default: '#0f1115', paper: '#161923' },
    divider: '#222741',
    // Explicitly pin the three text tiers: MUI 9 Typography color only accepts the
    // textSecondary/textDisabled camelCase names; the three tiers map to §2.1 text/text-2/text-3.
    text: {
      primary: '#f3f4f6',
      secondary: '#9ca3af',
      disabled: '#6b7280',
    },
  },
  shape: { borderRadius: 12 },
  typography: {
    fontFamily: '"Noto Sans CJK SC", "PingFang SC", "Microsoft YaHei", system-ui, sans-serif',
    fontSize: 13,
  },
  components: {
    MuiListItemButton: {
      defaultProps: { dense: true },
    },
    MuiPaper: {
      styleOverrides: {
        rounded: { borderRadius: 16 },
      },
    },
    MuiButton: {
      styleOverrides: {
        root: { borderRadius: 999, textTransform: 'none' },
      },
    },
  },
});
