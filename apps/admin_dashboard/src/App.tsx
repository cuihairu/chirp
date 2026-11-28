import React, { useState, useEffect } from 'react';
import { BrowserRouter as Router, Routes, Route, Link } from 'react-router-dom';
import {
  Box, CssBaseline, Drawer, AppBar, Toolbar, List, Typography,
  Divider, IconButton, ListItem, ListItemButton, ListItemIcon,
  ListItemText, ThemeProvider, createTheme
} from '@mui/material';
import {
  Dashboard as DashboardIcon,
  People as PeopleIcon,
  Chat as ChatIcon,
  Settings as SettingsIcon,
  Menu as MenuIcon,
  ChevronLeft as ChevronLeftIcon
} from '@mui/icons-material';

// Pages
import Dashboard from './pages/Dashboard';
import Users from './pages/Users';
import Channels from './pages/Channels';
import Messages from './pages/Messages';
import Settings from './pages/Settings';

const drawerWidth = 240;

const theme = createTheme({
  palette: {
    mode: 'dark',
    // CHIRP-UX-001 §4.6: same palette as all clients (indigo primary / §2.1 dark base / three text tiers).
    primary: {
      main: '#6366f1',
      contrastText: '#ffffff',
    },
    secondary: {
      main: '#a5b4fc',
    },
    background: {
      default: '#0f1115',
      paper: '#161923',
    },
    divider: '#222741',
    text: {
      primary: '#f3f4f6',
      secondary: '#9ca3af',
      disabled: '#6b7280',
    },
  },
  shape: { borderRadius: 12 },
});

function App() {
  const [mobileOpen, setMobileOpen] = useState(false);
  const [stats, setStats] = useState({
    totalUsers: 0,
    onlineUsers: 0,
    totalMessages: 0,
    activeChannels: 0,
  });

  // Fetch stats on mount
  useEffect(() => {
    fetchStats();
    const interval = setInterval(fetchStats, 5000); // Poll every 5s
    return () => clearInterval(interval);
  }, []);

  const fetchStats = async () => {
    try {
      // In production, fetch from actual API
      const response = await fetch('/api/stats');
      if (response.ok) {
        const data = await response.json();
        // A 200 with missing/non-numeric fields must not blank the shell:
        // the header renders stats.onlineUsers.toLocaleString() on every
        // tick, so undefined would throw out of the render.
        const num = (v: unknown) => (typeof v === 'number' && Number.isFinite(v) ? v : 0);
        setStats({
          totalUsers: num(data.totalUsers),
          onlineUsers: num(data.onlineUsers),
          totalMessages: num(data.totalMessages),
          activeChannels: num(data.activeChannels),
        });
      }
    } catch (error) {
      console.error('Failed to fetch stats:', error);
    }
  };

  const handleDrawerToggle = () => {
    setMobileOpen(!mobileOpen);
  };

  const drawer = (
    <div>
      <Toolbar>
        <Typography variant="h6" noWrap component="div" sx={{ fontWeight: 'bold' }}>
          Chirp Admin
        </Typography>
      </Toolbar>
      <Divider />
      <List>
        <ListItem disablePadding>
          <ListItemButton component={Link} to="/">
            <ListItemIcon><DashboardIcon /></ListItemIcon>
            <ListItemText primary="Dashboard" />
          </ListItemButton>
        </ListItem>
        <ListItem disablePadding>
          <ListItemButton component={Link} to="/users">
            <ListItemIcon><PeopleIcon /></ListItemIcon>
            <ListItemText primary="Users" />
          </ListItemButton>
        </ListItem>
        <ListItem disablePadding>
          <ListItemButton component={Link} to="/channels">
            <ListItemIcon><ChatIcon /></ListItemIcon>
            <ListItemText primary="Channels" />
          </ListItemButton>
        </ListItem>
        <ListItem disablePadding>
          <ListItemButton component={Link} to="/messages">
            <ListItemIcon><ChatIcon /></ListItemIcon>
            <ListItemText primary="Messages" />
          </ListItemButton>
        </ListItem>
        <ListItem disablePadding>
          <ListItemButton component={Link} to="/settings">
            <ListItemIcon><SettingsIcon /></ListItemIcon>
            <ListItemText primary="Settings" />
          </ListItemButton>
        </ListItem>
      </List>
    </div>
  );

  return (
    // The drawer Links and Routes need a router context; main.tsx mounts
    // <App /> bare, so the provider has to live here (the BrowserRouter
    // import was previously unused and the app crashed on first paint).
    <Router>
      <ThemeProvider theme={theme}>
        <Box sx={{ display: 'flex' }}>
          <CssBaseline />
          <AppBar
            position="fixed"
            sx={{
              width: { sm: `calc(100% - ${drawerWidth}px)` },
              ml: { sm: `${drawerWidth}px` },
            }}
          >
            <Toolbar>
              <IconButton
                color="inherit"
                aria-label="open drawer"
                edge="start"
                onClick={handleDrawerToggle}
                sx={{ mr: 2, display: { sm: 'none' } }}
              >
                <MenuIcon />
              </IconButton>
              <Typography variant="h6" noWrap component="div">
                Chirp Admin Dashboard
              </Typography>
              <Box sx={{ flexGrow: 1 }} />
              <Box sx={{ display: 'flex', gap: 2, alignItems: 'center' }}>
                <Typography variant="body2">
                  Online: <strong>{stats.onlineUsers.toLocaleString()}</strong>
                </Typography>
                <Typography variant="body2">
                  Messages: <strong>{stats.totalMessages.toLocaleString()}</strong>
                </Typography>
              </Box>
            </Toolbar>
          </AppBar>
          <Box
            component="nav"
            sx={{ width: { sm: drawerWidth }, flexShrink: { sm: 0 } }}
          >
            <Drawer
              variant="temporary"
              open={mobileOpen}
              onClose={handleDrawerToggle}
              ModalProps={{ keepMounted: true }}
              sx={{
                display: { xs: 'block', sm: 'none' },
                '& .MuiDrawer-paper': { boxSizing: 'border-box', width: drawerWidth },
              }}
            >
              {drawer}
            </Drawer>
            <Drawer
              variant="permanent"
              sx={{
                display: { xs: 'none', sm: 'block' },
                '& .MuiDrawer-paper': { boxSizing: 'border-box', width: drawerWidth },
              }}
              open
            >
              {drawer}
            </Drawer>
          </Box>
          <Box
            component="main"
            sx={{
              flexGrow: 1,
              p: 3,
              width: { sm: `calc(100% - ${drawerWidth}px)` },
              minHeight: '100vh',
              bgcolor: 'background.default',
            }}
          >
            <Toolbar />
            <Routes>
              <Route path="/" element={<Dashboard stats={stats} />} />
              <Route path="/users" element={<Users />} />
              <Route path="/channels" element={<Channels />} />
              <Route path="/messages" element={<Messages />} />
              <Route path="/settings" element={<Settings />} />
            </Routes>
          </Box>
        </Box>
      </ThemeProvider>
    </Router>
  );
}

export default App;
