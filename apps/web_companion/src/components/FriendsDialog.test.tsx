import { describe, expect, it, vi } from 'vitest';
import { fireEvent, screen, waitFor } from '@testing-library/react';
import { MsgID } from '@chirp/proto/gateway';
import { FriendAcceptedNotify, PresenceStatus } from '@chirp/proto/social';
import { renderLoggedIn } from '../test-utils';
import { addFriend, addPendingIn } from '../state/friend_store';
import { FakeChatConnection } from '../state/test_helpers';
import FriendsDialog from './FriendsDialog';
import { zh } from '../i18n/zh';

describe('FriendsDialog', () => {
  /** MUI puts MuiBadge-invisible on the inner badge span, not the testid root. */
  const dotVisible = (testid: string): boolean => {
    const badge = screen.getByTestId(testid).querySelector('.MuiBadge-badge.MuiBadge-dot');
    return badge !== null && !badge.classList.contains('MuiBadge-invisible');
  };

  it('lists friends with live presence dots and refreshes presence on open', async () => {
    const social = new FakeChatConnection();
    social.setResponder(async (msgId) => {
      if (msgId === MsgID.GET_PRESENCE_REQ) {
        return {
          code: 0,
          presences: [
            { userId: 'user_b', status: PresenceStatus.ONLINE, statusMessage: 'hello' },
          ],
        };
      }
      return { code: 0 };
    });
    await renderLoggedIn(<FriendsDialog open onClose={vi.fn()} onOpenChannel={vi.fn()} />, {
      socialConn: social,
      prepare: ({ services }) => {
        addFriend(services.friends, 'user_b');
        addFriend(services.friends, 'user_c');
      },
    });

    await waitFor(() =>
      expect(social.requests.some((r) => r.msgId === MsgID.GET_PRESENCE_REQ)).toBe(true),
    );
    await waitFor(() => expect(screen.getByText('user_b')).toBeTruthy());
    // user_b came back ONLINE from the pull; user_c has no snapshot.
    expect(dotVisible('presence-user_b')).toBe(true);
    expect(dotVisible('presence-user_c')).toBe(false);
  });

  it('sends an add request and surfaces the outgoing pending marker', async () => {
    const social = new FakeChatConnection();
    social.setResponder(async () => ({ code: 0 }));
    await renderLoggedIn(<FriendsDialog open onClose={vi.fn()} onOpenChannel={vi.fn()} />, {
      socialConn: social,
    });

    fireEvent.change(screen.getByTestId('friend-add-input').querySelector('input')!, {
      target: { value: 'user_d' },
    });
    fireEvent.click(screen.getByRole('button', { name: zh.social.add }));

    await waitFor(() =>
      expect(
        social.requests.some(
          (r) =>
            r.msgId === MsgID.ADD_FRIEND_REQ &&
            (r.req as { targetUserId: string }).targetUserId === 'user_d',
        ),
      ).toBe(true),
    );
    await waitFor(() => expect(screen.getByText(zh.social.pendingOut('user_d'))).toBeTruthy());
  });

  it('rejects a self-add and shows add failures inline', async () => {
    const social = new FakeChatConnection();
    social.setResponder(async () => ({ code: 8 })); // e.g. already friends
    await renderLoggedIn(<FriendsDialog open onClose={vi.fn()} onOpenChannel={vi.fn()} />, {
      socialConn: social,
    });

    const input = screen.getByTestId('friend-add-input').querySelector('input')!;
    fireEvent.change(input, { target: { value: 'user_a' } });
    fireEvent.click(screen.getByRole('button', { name: zh.social.add }));
    expect(screen.getByText(zh.social.addSelf)).toBeTruthy();

    fireEvent.change(input, { target: { value: 'user_b' } });
    fireEvent.click(screen.getByRole('button', { name: zh.social.add }));
    await waitFor(() => expect(screen.getByText(zh.social.addFailed)).toBeTruthy());
  });

  it('accepting a pending request books the sender into the roster', async () => {
    const social = new FakeChatConnection();
    social.setResponder(async () => ({ code: 0 }));
    await renderLoggedIn(<FriendsDialog open onClose={vi.fn()} onOpenChannel={vi.fn()} />, {
      socialConn: social,
      prepare: async ({ services }) => {
        // Bring the notify handlers up (only socialApi.login does that); the
        // seeded request must survive the login roster pull, so seed after.
        await services.socialApi?.login('user_a');
        addPendingIn(services.friends, 'req-1', 'user_b');
      },
    });
    expect(screen.getByText(zh.social.requestFrom('user_b'))).toBeTruthy();

    fireEvent.click(screen.getByTestId('accept-user_b'));
    await waitFor(() =>
      expect(social.requests.some((r) => r.msgId === MsgID.FRIEND_REQUEST_ACTION_REQ)).toBe(true),
    );
    // The server books the friendship via the ACCEPTED notify (user_id =
    // the other party); the client no longer keeps local accept-side books.
    social.emit(
      MsgID.FRIEND_ACCEPTED_NOTIFY,
      FriendAcceptedNotify.encode(
        FriendAcceptedNotify.fromPartial({ userId: 'user_b' }),
      ).finish(),
    );
    // The request row is gone and user_b joined the friend list.
    await waitFor(() =>
      expect(screen.queryByText(zh.social.requestFrom('user_b'))).toBeNull(),
    );
    await waitFor(() => expect(screen.getByText('user_b')).toBeTruthy());
  });

  it('loads the friend-online notify pref and toggles it (3025/3027)', async () => {
    const social = new FakeChatConnection();
    let pref = false; // value stored on the server: off
    social.setResponder(async (msgId, req) => {
      if (msgId === MsgID.GET_NOTIFY_PREFS_REQ) {
        return { code: 0, prefs: { friendOnlineNotify: pref } };
      }
      if (msgId === MsgID.SET_NOTIFY_PREFS_REQ) {
        pref = (req as { prefs?: { friendOnlineNotify?: boolean } }).prefs?.friendOnlineNotify ?? true;
        return { code: 0, prefs: { friendOnlineNotify: pref } };
      }
      return { code: 0 };
    });
    await renderLoggedIn(<FriendsDialog open onClose={vi.fn()} onOpenChannel={vi.fn()} />, {
      socialConn: social,
    });

    // Opening the panel pulls the current pref (server remembers off).
    await waitFor(() =>
      expect(social.requests.some((r) => r.msgId === MsgID.GET_NOTIFY_PREFS_REQ)).toBe(true),
    );
    const input = screen
      .getByTestId('friend-online-notify-switch')
      .querySelector('input') as HTMLInputElement;
    await waitFor(() => expect(input.checked).toBe(false));

    // Turning the switch on → SET_NOTIFY_PREFS goes out with an explicit true.
    fireEvent.click(input);
    await waitFor(() => expect(input.checked).toBe(true));
    const setReq = social.requests.find((r) => r.msgId === MsgID.SET_NOTIFY_PREFS_REQ);
    expect(setReq).toBeDefined();
    expect(setReq!.req).toMatchObject({ prefs: { friendOnlineNotify: true } });
  });

  it('loads the dm restriction switch and toggles it (2255-2257)', async () => {
    // The anti-harassment switch goes over the chat-plane connection (not socialConn).
    let enabled = true; // value stored on the server: on
    const mounted = await renderLoggedIn(
      <FriendsDialog open onClose={vi.fn()} onOpenChannel={vi.fn()} />,
      {
        responder: async (msgId, req) => {
          if (msgId === MsgID.GET_DM_RESTRICTION_REQ) {
            return { code: 0, enabled };
          }
          if (msgId === MsgID.SET_DM_RESTRICTION_REQ) {
            enabled = (req as { enabled?: boolean }).enabled ?? false;
            return { code: 0, enabled };
          }
          return { code: 0 };
        },
      },
    );

    // Opening the panel pulls the current switch (server remembers on).
    await waitFor(() =>
      expect(mounted.conn.requests.some((r) => r.msgId === MsgID.GET_DM_RESTRICTION_REQ)).toBe(true),
    );
    const input = screen
      .getByTestId('dm-restriction-switch')
      .querySelector('input') as HTMLInputElement;
    await waitFor(() => expect(input.checked).toBe(true));

    // Turning the switch off → SET_DM_RESTRICTION goes out with an explicit false.
    fireEvent.click(input);
    await waitFor(() => expect(input.checked).toBe(false));
    const setReq = mounted.conn.requests.find((r) => r.msgId === MsgID.SET_DM_RESTRICTION_REQ);
    expect(setReq).toBeDefined();
    expect(setReq!.req).toMatchObject({ enabled: false });
  });

  it('opens a private channel when messaging a friend', async () => {
    const onOpenChannel = vi.fn();
    const social = new FakeChatConnection();
    social.setResponder(async () => ({ code: 0 })); // the open-effect presence pull
    await renderLoggedIn(
      <FriendsDialog open onClose={vi.fn()} onOpenChannel={onOpenChannel} />,
      {
        socialConn: social,
        prepare: ({ services }) => {
          addFriend(services.friends, 'user_b');
        },
      },
    );
    await waitFor(() => expect(screen.getByText('user_b')).toBeTruthy());

    fireEvent.click(screen.getByRole('button', { name: zh.social.message }));
    expect(onOpenChannel).toHaveBeenCalledWith('p:user_a|user_b');
  });
});
