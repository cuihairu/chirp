import { createTheme } from '@mui/material/styles';

// Dark chat-density theme shared by every page.
// CHIRP-UX-001 §4.5: same palette as desktop (indigo primary + §2.1 dark spec state),
// radius scale and the three text tiers aligned to §2.3.
export const theme = createTheme({
  palette: {
    mode: 'dark',
    primary: { main: '#6366f1', contrastText: '#ffffff' },
    secondary: { main: '#a5b4fc' },
    background: { default: '#0f1115', paper: '#161923' },
    divider: '#222741',
    // Explicitly pin the three text tiers (camelCase spelling; comment-history lesson in the original file):
    // same three tiers as desktop, §2.1 text/text-2/text-3.
    text: {
      primary: '#f3f4f6',
      secondary: '#9ca3af',
      disabled: '#6b7280',
    },
  },
  shape: { borderRadius: 12 },
  typography: {
    fontSize: 13,
  },
  components: {
    MuiDrawer: {
      styleOverrides: {
        paper: { backgroundColor: '#161923' },
      },
    },
  },
});
