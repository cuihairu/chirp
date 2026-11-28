import { isPermissionGranted, requestPermission, sendNotification } from '@tauri-apps/plugin-notification';
import { shouldNotifyFor } from '../api/desktop_notify';

/**
 * Desktop notification facade: inside the Tauri shell it goes through the notification
 * plugin (webkit2gtk system notifications); the pure-browser dev environment falls back
 * to the Web Notification API. Both states degrade by probing and never throw.
 */
const inTauri = (): boolean => typeof window !== 'undefined' && '__TAURI_INTERNALS__' in window;

export async function ensureNotifyPermission(): Promise<boolean> {
  try {
    if (inTauri()) {
      if (await isPermissionGranted()) return true;
      const granted = await requestPermission();
      return granted === 'granted';
    }
    if (typeof Notification === 'undefined') return false;
    if (Notification.permission === 'granted') return true;
    if (Notification.permission === 'denied') return false;
    return (await Notification.requestPermission()) === 'granted';
  } catch {
    return false;
  }
}

export function fireNotify(title: string, body: string, tag: string, onClick: () => void): void {
  try {
    if (inTauri()) {
      sendNotification({ title, body });
      // Tauri notifications have no onclick callback (the system notification center
      // takes over on desktop); window focus is done by the user clicking the taskbar.
      // The tag semantics are reserved for future per-conversation dedup.
      void tag;
      return;
    }
    if (typeof Notification === 'undefined' || Notification.permission !== 'granted') return;
    const n = new Notification(title, { body, tag });
    n.onclick = () => {
      window.focus();
      onClick();
      n.close();
    };
  } catch {
    // Notification failures are silent: the message itself is still in the conversation.
  }
}

export { shouldNotifyFor };
