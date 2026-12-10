import ChirpAppCore
import ChirpProtocol
import ChirpProtos
// trimmingCharacters(in:)/Date() come from Foundation; the original single-file
// AppModel resolved them through SwiftUI/UIKit's re-export, this file cannot.
import Foundation

/// Friends/presence surface (P4c) and group panel (P4e): roster pulls,
/// friend requests/removal, presence switching, group member management, and
/// attribution/title lookups. Split off as an AppModel extension (a pure
/// move); state fields and chat-event orchestration remain in
/// AppModel.swift.
@MainActor
extension AppModel {
    // ---- Friends/presence surface (P4c) ---------------------------------------

    /// Full refresh of the friends panel (called when it opens): after the
    /// roster is swapped in, batch-pull presence once for everyone on it.
    /// Either path failing sets the fallback text and the panel still opens —
    /// missing presence only affects the status dot.
    func loadFriends() {
        guard let service = service else {
            socialPanelNotice = "尚未登录"
            return
        }
        socialPanelNotice = nil
        service.refreshFriends()
            .flatMap { [weak self] _ -> Promise<Chirp_Common_ErrorCode> in
                guard let self = self, let service = self.service else {
                    return Promise<Chirp_Common_ErrorCode>.completed(.ok)
                }
                return service.pullPresence(of: service.friends.friends())
            }
            .onComplete { [weak self] outcome in
                Task { @MainActor in
                    guard let self = self else { return }
                    self.rebuildSocial()
                    if case .failure(let err) = outcome {
                        self.socialPanelNotice = "名册拉取失败:\(err.localizedDescription)"
                    }
                }
            }
    }

    /// Change my own presence (broadcast to friends). On failure only a
    /// toast is shown; the panel keeps its previous value.
    func setMyPresence(_ status: Chirp_Social_PresenceStatus) {
        guard let service = service else { return }
        service.setPresence(status).onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self else { return }
                switch outcome {
                case .success(let code) where code == .ok:
                    self.myPresence = status
                case .success(let code):
                    self.toast = "状态切换被拒:\(self.codeName(code))"
                case .failure(let err):
                    self.toast = "状态切换失败:\(err.localizedDescription)"
                }
            }
        }
    }

    /// Send a friend request (empty id / own id are guarded in the service;
    /// here only whitespace is trimmed).
    func addFriendTapped(targetUserId: String) {
        let target = targetUserId.trimmingCharacters(in: .whitespaces)
        guard !target.isEmpty, let service = service else { return }
        service.addFriend(targetUserId: target).onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self else { return }
                switch outcome {
                case .success(let code) where code == .ok:
                    self.toast = "已向 \(target) 发出好友申请"
                    self.rebuildSocial()
                case .success(let code):
                    self.toast = "申请被拒:\(self.codeName(code))"
                case .failure(let err):
                    self.toast = "申请失败:\(err.localizedDescription)"
                }
            }
        }
    }

    /// Accept/decline an incoming request; the roster is patched by
    /// FRIEND_ACCEPTED_NOTIFY.
    func respondToRequestTapped(requestId: String, accept: Bool) {
        guard let service = service else { return }
        service.respondToRequest(requestId: requestId, accept: accept)
            .onComplete { [weak self] outcome in
                Task { @MainActor in
                    guard let self = self else { return }
                    switch outcome {
                    case .success(let code) where code == .ok:
                        self.rebuildSocial()
                    case .success(let code):
                        self.toast = "处理被拒:\(self.codeName(code))"
                    case .failure(let err):
                        self.toast = "处理失败:\(err.localizedDescription)"
                    }
                }
            }
    }

    /// Remove a friend (server-side symmetric and idempotent; the other side
    /// is informed via notify).
    func removeFriendTapped(userId: String) {
        guard let service = service else { return }
        service.removeFriend(targetUserId: userId).onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self else { return }
                switch outcome {
                case .success(let code) where code == .ok:
                    self.rebuildSocial()
                case .success(let code):
                    self.toast = "删除被拒:\(self.codeName(code))"
                case .failure(let err):
                    self.toast = "删除失败:\(err.localizedDescription)"
                }
            }
        }
    }

    /// Roster/requests/presence → @Published view rows. A snapshot whose TTL
    /// has expired (no delta for 70s) renders as offline; a missed disconnect
    /// notify is backstopped by this layer.
    func rebuildSocial() {
        guard let service = service else {
            socialFriends = []
            pendingRequests = []
            pendingOutIds = []
            return
        }
        let nowMs = Int64(Date().timeIntervalSince1970 * 1000)
        socialFriends = service.friends.friends().map { userId in
            let fresh = service.presence.isFresh(userId, nowMs: nowMs)
            let entry = fresh ? service.presence.entry(userId) : nil
            return SocialFriendRow(
                userId: userId,
                status: entry?.status ?? .offline,
                statusMessage: entry?.statusMessage ?? "")
        }
        pendingRequests = service.friends.pendingIn()
        pendingOutIds = service.friends.pendingOut()
    }

    // ---- Group panel (P4e, aligned with the web GroupDialogs) ---------------

    /// Roster mirror → @Published (session-list row titles also take their
    /// names from here).
    func refreshGroupsRoster() {
        groupRoster = service?.groups.entries() ?? []
    }

    /// Group settings panel opening: clear the previous list and pull the
    /// current group's members (same as the web opening its Dialog).
    func openGroupPanel(groupId: String) {
        groupMembers = []
        groupPanelNotice = nil
        loadGroupMembers(groupId: groupId)
    }

    func loadGroupMembers(groupId: String) {
        guard let service = service else { return }
        service.loadGroupMembers(groupId: groupId).onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self else { return }
                switch outcome {
                case .success(let resp):
                    if resp.code == .ok {
                        self.groupMembers = resp.members
                        self.groupPanelNotice = resp.members.isEmpty ? "尚无成员" : nil
                    } else {
                        self.groupPanelNotice = "成员拉取被拒:\(self.codeName(resp.code))"
                    }
                case .failure(let err):
                    self.groupPanelNotice = "成员拉取失败:\(err.localizedDescription)"
                }
            }
        }
    }

    /// Create a group and show its chat surface (same as the web entering the
    /// channel after creation). A first invite is required because group
    /// creation is invite-only here: no social-plane add API exists yet, and
    /// a creator-only group could never grow. The creator is the only one
    /// who can open a freshly created group's settings sheet, so it is also
    /// the only place left where a first member can be added.
    func createGroupTapped(name: String, invite: String) {
        let trimmed = name.trimmingCharacters(in: .whitespaces)
        guard !trimmed.isEmpty, !invite.isEmpty, let service = service else { return }
        service.createGroup(name: trimmed).onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self else { return }
                switch outcome {
                case .success(let groupId) where !groupId.isEmpty:
                    self.toast = "群已创建 · 在群设置里添加首位成员 \(invite)"
                    self.refreshSessions()
                    self.refreshGroupsRoster()
                    self.requestGroupChat(groupId: groupId)
                case .success:
                    self.toast = "建群失败(服务端拒绝或断线)"
                case .failure(let err):
                    self.toast = "建群失败:\(err.localizedDescription)"
                }
            }
        }
    }

    /// Invite into a group (INVITE joins directly, no pending-confirmation
    /// state — same as the web's "add member"). On success the member list is
    /// re-pulled (both the member count and the roster are server-
    /// authoritative).
    func inviteToGroupTapped(groupId: String, targetUserId: String) {
        let target = targetUserId.trimmingCharacters(in: .whitespaces)
        guard !target.isEmpty, let service = service else { return }
        service.inviteToGroup(groupId: groupId, targetUserId: target)
            .onComplete { [weak self] outcome in
                Task { @MainActor in
                    guard let self = self else { return }
                    switch outcome {
                    case .success(let code) where code == .ok:
                        self.toast = "已添加 \(target)"
                        self.loadGroupMembers(groupId: groupId)
                    case .success(let code):
                        self.toast = "添加被拒:\(self.codeName(code))"
                    case .failure(let err):
                        self.toast = "添加失败:\(err.localizedDescription)"
                    }
                }
            }
    }

    /// Owner kicks a member; the member list is re-pulled on success.
    func kickGroupMemberTapped(groupId: String, targetUserId: String) {
        guard let service = service else { return }
        service.kickMember(groupId: groupId, targetUserId: targetUserId)
            .onComplete { [weak self] outcome in
                Task { @MainActor in
                    guard let self = self else { return }
                    switch outcome {
                    case .success(let code) where code == .ok:
                        self.toast = "已移出 \(targetUserId)"
                        self.loadGroupMembers(groupId: groupId)
                    case .success(let code):
                        self.toast = "移出被拒:\(self.codeName(code))"
                    case .failure(let err):
                        self.toast = "移出失败:\(err.localizedDescription)"
                    }
                }
            }
    }

    /// Set a group alias (self or MODERATOR+ may change it): empty string =
    /// clear. The raw response is returned and the shell picks the message by
    /// code; the snapshot is refreshed via 2124 notify (the actor themselves
    /// is in the fan-out list, so no local mutation), and memberRow and
    /// message attribution re-render with the aliases snapshot.
    func setGroupAliasTapped(groupId: String, targetUserId: String, alias: String) {
        guard let service = service else { return }
        service.setMemberAlias(groupId: groupId, targetUserId: targetUserId, alias: alias)
            .onComplete { [weak self] outcome in
                Task { @MainActor in
                    guard let self = self else { return }
                    switch outcome {
                    case .success(let resp) where resp.code == .ok:
                        self.toast = alias.isEmpty ? "已清除群昵称" : "已设置群昵称"
                    case .success(let resp):
                        self.toast = "群昵称被拒:\(self.codeName(resp.code))"
                    case .failure(let err):
                        self.toast = "群昵称失败:\(err.localizedDescription)"
                    }
                }
            }
    }

    /// Group mute (MODERATOR+; seconds=0 unmutes): the raw response is
    /// returned and the message picked by code; both the member-row badge and
    /// the send gate read the server's muted_until_ts and refresh via a
    /// 2252 notify → roster re-pull, so no re-pull happens here (same as
    /// web/harmony).
    func setGroupMuteTapped(groupId: String, targetUserId: String, seconds: Int64) {
        guard let service = service else { return }
        service.setGroupMute(groupId: groupId, targetUserId: targetUserId, seconds: seconds)
            .onComplete { [weak self] outcome in
                Task { @MainActor in
                    guard let self = self else { return }
                    switch outcome {
                    case .success(let resp) where resp.code == .ok:
                        self.toast = seconds == 0 ? "已解除禁言" : "已禁言"
                    case .success(let resp):
                        self.toast = "禁言被拒:\(self.codeName(resp.code))"
                    case .failure(let err):
                        self.toast = "禁言失败:\(err.localizedDescription)"
                    }
                }
            }
    }

    /// Leave a group; on success the sessionDropped event pops the stack and
    /// closes the panel (same as the web's onLeft navigation pop).
    func leaveGroupTapped(groupId: String) {
        guard let service = service else { return }
        service.leaveGroup(groupId: groupId).onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self else { return }
                switch outcome {
                case .success(let code) where code == .ok:
                    self.toast = "已退出群组"
                case .success(let code):
                    self.toast = "退群被拒:\(self.codeName(code))"
                case .failure(let err):
                    self.toast = "退群失败:\(err.localizedDescription)"
                }
            }
        }
    }

    /// Group-chat attribution lookup: when the active conversation is a
    /// group, read the aliases snapshot (empty = not set); otherwise fall
    /// back to an empty string and let the caller fall back to the real name
    /// or ID (counterpart of the web groupAliasOf).
    func groupAlias(of userId: String) -> String {
        guard let channel = activeChannel, channel.kind == .group, let service = self.service
        else { return "" }
        return service.aliases.aliasOf(groupId: channel.channelId, userId: userId)
    }

    /// Conversation row / chat surface title: DMs show the peer id, groups
    /// show the group name (falling back to the group id when the roster has
    /// no name, same as the web).
    func sessionTitle(_ session: SessionIndex.Summary) -> String {
        switch session.kind {
        case .dm: return session.peerId
        case .group: return groupName(session.peerId)
        }
    }

    /// Chat surface title (key-addressed; used by ChatView navigationTitle).
    func chatTitle(forKey key: String) -> String {
        guard let channel = SessionChannel(key: key, selfId: currentUserId) else {
            return key
        }
        switch channel.kind {
        case .dm: return channel.peerId
        case .group: return groupName(channel.peerId)
        }
    }

    /// Group name (falls back to the group id when unnamed); the owner check
    /// is for the settings panel.
    func groupName(_ groupId: String) -> String {
        service?.groups.name(groupId: groupId) ?? groupId
    }

    var isGroupOwner: Bool {
        guard let channel = activeChannel, channel.kind == .group,
            let service = service,
            let entry = service.groups.entry(groupId: channel.peerId)
        else { return false }
        return entry.ownerId == currentUserId
    }
}
