import { createTheme } from '@mui/material/styles';

// 桌面聊天 App 深色主题（CHIRP-UX-001 §4.4）：主色青绿 → indigo
// （桌面原型既有裁决成文化），与移动/harmony 同一色板。保留桌面布局，
// 只对齐色彩/字阶/圆角/按钮语言。
export const theme = createTheme({
  palette: {
    mode: 'dark',
    // contrastText 显式钉住主色底上的文字色：indigo #6366f1 底上白字
    // 对比 ≥4.5:1（自气泡文字经 primary.contrastText 一处跟随）。
    primary: { main: '#6366f1', contrastText: '#ffffff' },
    secondary: { main: '#a5b4fc' },
    background: { default: '#0f1115', paper: '#161923' },
    divider: '#222741',
    // 显式钉住三级文本层级：MUI 9 的 Typography color 只认 textSecondary/
    // textDisabled 驼峰写法；三档数值 §2.1 text/text-2/text-3。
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
