import ChirpAppCore
import ChirpProtos
import SwiftUI

/// Group settings panel (tokenized per draft 10, P4e, aligned with the web
/// GroupSettingsDialog): add members (INVITE joins directly), member list
/// (owner marker, owner can kick others, MODERATOR+ long-press to mute or
/// change group alias), leave group (after confirming, the sessionDropped
/// event pops the chat surface back to the list). Presented as a sheet; Done
/// closes it.
struct GroupSettingsView: View {
    @EnvironmentObject var model: AppModel
    @Environment(\.dismiss) private var dismiss
    let groupId: String
    @State private var inviteTarget = ""
    @State private var aliasNameInput = ""
    @State private var confirmLeave = false
    @State private var aliasTarget: String?
    @State private var aliasInput = ""
    @State private var muteTarget: String?
    @State private var muteInput = ""

    private var ownerId: String? {
        model.groupRoster.first { $0.groupId == groupId }?.ownerId
    }

    private var amOwner: Bool {
        ownerId == model.currentUserId
    }

    /// MODERATOR+ may mute others / change group aliases (role comes from
    /// the delivered roster, same contract as the web isModeratorPlus); when
    /// the roster is not loaded, fall back to owner identity.
    private var canModerate: Bool {
        if let mine = model.groupMembers.first(where: { $0.userID == model.currentUserId }) {
            return mine.role.rawValue >= Chirp_Chat_GroupMemberRole.moderator.rawValue
        }
        return amOwner
    }

    /// The mute badge keys off the server timestamp and the local clock
    /// extinguishes it at expiry (no local state is persisted).
    private func isMuted(_ member: Chirp_Chat_GroupMember) -> Bool {
        member.mutedUntilTs > Int64(Date.now.timeIntervalSince1970 * 1000)
    }

    var body: some View {
        NavigationStack {
            List {
                groupSection
                inviteSection
                membersSection
                leaveSection
            }
            .listStyle(.plain)
            .scrollContentBackground(.hidden)
            .background(Theme.bg)
            .navigationTitle("群组设置:\(model.groupName(groupId))")
            .navigationBarTitleDisplayMode(.inline)
            .toolbarBackground(Theme.bg, for: .navigationBar)
            .toolbarBackground(.visible, for: .navigationBar)
            .toolbarColorScheme(.dark, for: .navigationBar)
            .toolbar {
                ToolbarItem(placement: .topBarLeading) {
                    Button {
                        model.loadGroupMembers(groupId: groupId)
                    } label: {
                        Image(systemName: "arrow.clockwise")
                    }
                    .accessibilityLabel("刷新成员")
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("完成") { dismiss() }
                }
            }
            .confirmationDialog("退出这个群组?", isPresented: $confirmLeave, titleVisibility: .visible) {
                Button("退出群组", role: .destructive) {
                    model.leaveGroupTapped(groupId: groupId)
                    dismiss()
                }
                Button("取消", role: .cancel) {}
            }
            .alert(
                "群昵称", isPresented: Binding(
                    get: { aliasTarget != nil },
                    set: { if !$0 { aliasTarget = nil } })
            ) {
                TextField("留空清除", text: $aliasInput)
                Button("确定") {
                    guard let target = aliasTarget else { return }
                    aliasTarget = nil
                    model.setGroupAliasTapped(
                        groupId: groupId, targetUserId: target,
                        alias: aliasInput.trimmingCharacters(in: .whitespaces))
                }
                Button("取消", role: .cancel) { aliasTarget = nil }
            } message: {
                Text("设置该成员在本群的显示名,留空即清除。")
            }
            .alert(
                "禁言(分钟)", isPresented: Binding(
                    get: { muteTarget != nil },
                    set: { if !$0 { muteTarget = nil } })
            ) {
                TextField("如 30(上限 43200)", text: $muteInput)
                    .keyboardType(.numberPad)
                Button("确定") {
                    guard let target = muteTarget else { return }
                    muteTarget = nil
                    // 0 / non-numeric / over the cap: silently drop it (same
                    // silent gate as web/harmony).
                    guard let minutes = Int(muteInput.trimmingCharacters(in: .whitespaces)),
                        minutes > 0, minutes <= 43200
                    else { return }
                    model.setGroupMuteTapped(
                        groupId: groupId, targetUserId: target,
                        seconds: Int64(minutes) * 60)
                }
                Button("取消", role: .cancel) { muteTarget = nil }
            } message: {
                Text("到期自动解禁;填 0 之外的超上限值将被拒绝。")
            }
            .onAppear {
                model.openGroupPanel(groupId: groupId)
                // Seed the read-only name field whenever the panel opens or
                // a group switch lands (no server rename RPC exists).
                aliasNameInput = model.groupName(groupId)
            }
        }
    }

    // ---- Group name -----------------------------------------------------------

    /// `chat.proto` has no rename RPC and CreateGroup carries no group id, so
    /// the name is fixed at creation. The field shows the current name
    /// read-only, the button stays disabled, and the caption names the gap
    /// (no fake local rename).
    private var groupSection: some View {
        Section {
            HStack(spacing: 8) {
                TextField("群组名称", text: $aliasNameInput)
                    .font(Theme.fontBody)
                    .foregroundStyle(Theme.textPrimary)
                    .disabled(true)
                    .chirpField()
                Button {
                    // Disabled: kept as the visible affordance for the
                    // protocol gap (the caption below explains it).
                } label: {
                    Text("修改")
                        .frame(width: 64)
                }
                .buttonStyle(ChirpButtonStyle(kind: .ghost))
                .disabled(true)
            }
            .listRowBackground(Color.clear)
            .listRowSeparator(.hidden)
            Text("群名在创建时确定;服务端暂无改名协议,此处只读,待协议补齐后开放。")
                .font(Theme.fontCaption)
                .foregroundStyle(Theme.textTertiary)
                .listRowBackground(Color.clear)
                .listRowSeparator(.hidden)
        } header: {
            sectionHeader("群组名称")
        }
    }

    // ---- Add members ----------------------------------------------------------

    private var inviteSection: some View {
        Section {
            HStack(spacing: 8) {
                TextField("成员用户 ID", text: $inviteTarget)
                    .font(Theme.fontBody)
                    .foregroundStyle(Theme.textPrimary)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .chirpField()
                Button {
                    let target = inviteTarget
                    inviteTarget = ""
                    model.inviteToGroupTapped(
                        groupId: groupId, targetUserId: target)
                } label: {
                    Text("添加")
                        .frame(width: 64)
                }
                .buttonStyle(ChirpButtonStyle(kind: .ghost))
                .disabled(inviteTarget.trimmingCharacters(in: .whitespaces).isEmpty)
            }
            .listRowBackground(Color.clear)
            .listRowSeparator(.hidden)
        } header: {
            sectionHeader("添加成员")
        }
    }

    // ---- Members --------------------------------------------------------------

    private var membersSection: some View {
        Section {
            if let notice = model.groupPanelNotice {
                Text(notice)
                    .font(Theme.fontSecondary)
                    .foregroundStyle(Theme.textTertiary)
                    .listRowBackground(Color.clear)
                    .listRowSeparator(.hidden)
            }
            ForEach(model.groupMembers, id: \.userID) { member in
                memberRow(member)
                    .listRowBackground(Theme.surface)
                    .listRowInsets(EdgeInsets(top: 4, leading: 0, bottom: 4, trailing: 0))
                    .listRowSeparator(.hidden)
            }
        } header: {
            sectionHeader("成员")
        }
    }

    private func memberRow(_ member: Chirp_Chat_GroupMember) -> some View {
        HStack(spacing: 12) {
            AvatarView(label: displayName(member), size: Theme.avatarSm)
            VStack(alignment: .leading, spacing: 2) {
                HStack(spacing: 6) {
                    // Display name: group alias > username > user ID (same
                    // contract as the web displayName).
                    Text(displayName(member))
                        .font(Theme.fontBodySemibold)
                        .foregroundStyle(Theme.textPrimary)
                        .lineLimit(1)
                    if member.userID == ownerId {
                        ChipText(text: "群主", tone: .game)
                    }
                }
                if !member.alias.isEmpty {
                    // When a group alias is set, the subtitle echoes the real
                    // identity (same as the web secondary).
                    Text(member.username.isEmpty ? member.userID : member.username)
                        .font(Theme.fontMeta)
                        .foregroundStyle(Theme.textTertiary)
                        .lineLimit(1)
                }
            }
            Spacer(minLength: 8)
            if isMuted(member) {
                // The badge only reflects server-side muted_until_ts; no
                // local state is written.
                ChipText(text: "已禁言", tone: .warn)
            }
            // Only the owner can kick members, and never themselves (same as
            // the web).
            if amOwner && member.userID != model.currentUserId {
                Button {
                    model.kickGroupMemberTapped(
                        groupId: groupId, targetUserId: member.userID)
                } label: {
                    Text("移出")
                }
                .font(Theme.fontSecondary)
                .foregroundStyle(Theme.danger)
                .buttonStyle(.plain)
            }
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 8)
        .contentShape(Rectangle())
        // Long-press menu: change group alias (self or MODERATOR+, same gate
        // as web/harmony); mute/unmute only for MODERATOR+ and never on
        // oneself — unmute goes straight through with seconds=0.
        .contextMenu {
            if member.userID == model.currentUserId || canModerate {
                Button {
                    aliasInput = member.alias
                    aliasTarget = member.userID
                } label: {
                    Label("改群昵称", systemImage: "pencil")
                }
            }
            if canModerate && member.userID != model.currentUserId {
                if isMuted(member) {
                    Button {
                        model.setGroupMuteTapped(
                            groupId: groupId, targetUserId: member.userID, seconds: 0)
                    } label: {
                        Label("解除禁言", systemImage: "mic")
                    }
                } else {
                    Button {
                        muteInput = ""
                        muteTarget = member.userID
                    } label: {
                        Label("禁言…", systemImage: "mic.slash")
                    }
                }
            }
        }
    }

    /// Display-name contract matches the previous version: group alias >
    /// username > user ID.
    private func displayName(_ member: Chirp_Chat_GroupMember) -> String {
        member.alias.isEmpty
            ? (member.username.isEmpty ? member.userID : member.username)
            : member.alias
    }

    // ---- Leave ----------------------------------------------------------------

    private var leaveSection: some View {
        Section {
            Button {
                confirmLeave = true
            } label: {
                Text("退出群组")
                    .frame(maxWidth: .infinity)
            }
            .buttonStyle(ChirpButtonStyle(kind: .danger))
            .listRowBackground(Color.clear)
            .listRowSeparator(.hidden)
        }
    }

    private func sectionHeader(_ title: String) -> some View {
        SectionLabel(text: title)
            .listRowBackground(Color.clear)
            .listRowInsets(EdgeInsets(top: 12, leading: 2, bottom: -2, trailing: 0))
    }
}

#Preview {
    GroupSettingsView(groupId: "g1").environmentObject(AppModel())
}
