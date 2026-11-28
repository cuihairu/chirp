import { createTheme } from '@mui/material/styles';

// Dark chat-density theme shared by every page.
// CHIRP-UX-001 §4.5：与桌面端同一色板（indigo 主色 + §2.1 深色规范态），
// 圆角阶与文本三档对齐 §2.3。
export const theme = createTheme({
  palette: {
    mode: 'dark',
    primary: { main: '#6366f1', contrastText: '#ffffff' },
    secondary: { main: '#a5b4fc' },
    background: { default: '#0f1115', paper: '#161923' },
    divider: '#222741',
    // 显式钉住三级文本层级（驼峰写法;注释历史教训见原文件）:
    // 与桌面端同款三档,§2.1 text/text-2/text-3。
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
