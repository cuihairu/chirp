import ChirpAppCore
import SwiftUI

/// Conversation list (tokenized per draft 01): derived from SessionIndex
/// (newest first, snapshot survives restarts per P6), tap to enter a chat
/// (shared key addressing for DM/group, P4e); DM rows support swipe-to-delete
/// (the List structure is kept, only the coloring is card-style). The two
/// primary actions (new DM / new group) present input dialogs. Navigation
/// uses a path: the stack is owned by this view, the friends panel / new-chat
/// entry / successful group creation request a hop via
/// model.pendingChatKey, and a kick / leaving a group pops the stack via
/// chatDismissToken.
struct SessionsView: View {
    @EnvironmentObject var model: AppModel
    @State private var newPeer = ""
    @State private var newGroupName = ""
    @State private var newGroupInvite = ""
    @State private var showNewPeerDialog = false
    @State private var showNewGroupDialog = false
    @State private var showDevices = false
    @State private var showFriends = false
    @State private var showPartyVoice = false
    @State private var showNotifications = false
    @State private var showProfile = false
    @State private var path: [String] = []

    var body: some View {
        NavigationStack(path: $path) {
            List {
                actions
                    .listRowBackground(Color.clear)
                    .listRowInsets(EdgeInsets(top: 4, leading: 0, bottom: 8, trailing: 0))
                    .listRowSeparator(.hidden)

                if model.sessionSummaries.isEmpty {
                    emptyState
                        .listRowBackground(Color.clear)
                        .listRowSeparator(.hidden)
                }

                groupedSection(kind: .dm, title: "私聊")
                groupedSection(kind: .group, title: "群聊")
            }
            .listStyle(.plain)
            .scrollContentBackground(.hidden)
            .background(Theme.bg)
            .navigationTitle("chirp")
            .navigationBarTitleDisplayMode(.inline)
            .toolbarBackground(Theme.bg, for: .navigationBar)
            .toolbarBackground(.visible, for: .navigationBar)
            .toolbarColorScheme(.dark, for: .navigationBar)
            .toolbar {
                ToolbarItem(placement: .topBarTrailing) {
                    Button { showFriends = true } label: {
                        Image(systemName: "person.2")
                    }
                    .accessibilityLabel("好友面板")
                }
                ToolbarItem(placement: .topBarTrailing) {
                    Button {
                        showPartyVoice = true
                    } label: {
                        Image(systemName: "person.3")
                    }
                    .accessibilityLabel("组队与语音面板")
                }
                ToolbarItem(placement: .topBarTrailing) {
                    Button {
                        model.loadRegisteredDevices()
                        showDevices = true
                    } label: {
                        Image(systemName: "laptopcomputer.and.iphone")
                    }
                    .accessibilityLabel("设备面板")
                }
                // Notification center (draft 04): bell entry + unread badge
                // (hidden after marking all as read).
                ToolbarItem(placement: .topBarTrailing) {
                    Button { showNotifications = true } label: {
                        Image(systemName: "bell")
                            .overlay(alignment: .topTrailing) {
                                if model.feedUnreadCount > 0 {
                                    Text(model.feedUnreadCount > 9 ? "9+" : "\(model.feedUnreadCount)")
                                        .font(Theme.fontChip)
                                        .foregroundStyle(.white)
                                        .padding(.horizontal, 4)
                                        .padding(.vertical, 1)
                                        .background(Capsule().fill(Theme.accent))
                                        .offset(x: 8, y: -6)
                                }
                            }
                    }
                    .accessibilityLabel("通知中心")
                }
                // Me tab (draft 05): avatar entry; logout moved into that
                // page (with double confirmation).
                ToolbarItem(placement: .topBarTrailing) {
                    Button { showProfile = true } label: {
                        AvatarView(label: model.currentUserId, size: 28)
                    }
                    .accessibilityLabel("我的")
                }
            }
            .sheet(isPresented: $showDevices) {
                DevicesView()
            }
            .sheet(isPresented: $showFriends) {
                FriendsView()
            }
            .sheet(isPresented: $showPartyVoice) {
                PartyVoiceView()
            }
            .sheet(isPresented: $showNotifications) {
                NotificationsView()
            }
            .sheet(isPresented: $showProfile) {
                ProfileView()
            }
            .navigationDestination(for: String.self) { key in
                ChatView(channelKey: key)
            }
            .alert("新的私聊", isPresented: $showNewPeerDialog) {
                TextField("对端用户 ID", text: $newPeer)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                Button("发起") {
                    let peer = newPeer.trimmingCharacters(in: .whitespaces)
                    newPeer = ""
                    guard !peer.isEmpty else { return }
                    model.requestChat(peerId: peer)
                }
                Button("取消", role: .cancel) { newPeer = "" }
            }
            .alert("新建群组", isPresented: $showNewGroupDialog) {
                // The first member is required: there is no social-plane add
                // API yet, and a creator-only group could never grow (the
                // creator adds the member in the group settings sheet right
                // after creation).
                TextField("群组名称", text: $newGroupName)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                TextField("成员用户 ID", text: $newGroupInvite)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                Button("创建") {
                    let name = newGroupName
                    let invite = newGroupInvite.trimmingCharacters(in: .whitespaces)
                    newGroupName = ""
                    newGroupInvite = ""
                    guard !name.isEmpty, !invite.isEmpty else { return }
                    model.createGroupTapped(name: name, invite: invite)
                }
                Button("取消", role: .cancel) {
                    newGroupName = ""
                    newGroupInvite = ""
                }
            }
        }
        .onAppear {
            // A navigation request set before mount (login success in the
            // same frame as mounting / a push tap landing before this view is
            // mounted): onChange only fires for changes after mount, so
            // consume once here (a redundant consume just reads nil, which
            // is harmless).
            if let key = model.pendingChatKey, !key.isEmpty {
                model.pendingChatKey = nil
                path = [key]
            }
        }
        .onChange(of: model.pendingChatKey) { _, key in
            guard let key, !key.isEmpty else { return }
            model.pendingChatKey = nil
            path = [key]
        }
        .onChange(of: model.notifTabRequest) { _, tab in
            guard let tab else { return }
            model.notifTabRequest = nil
            switch tab {
            case .friends: showFriends = true
            case .party: showPartyVoice = true
            }
        }
        .onChange(of: model.chatDismissToken) { _, _ in
            // Kicked from / left a group: the chat surface is on top of the
            // stack, so this layer pops everything back to the list.
            path.removeAll()
        }
    }

    /// Two primary actions (draft 01): primary for new DM + ghost for new
    /// group.
    private var actions: some View {
        HStack(spacing: 10) {
            Button {
                showNewPeerDialog = true
            } label: {
                Label("新的私聊", systemImage: "bubble.left.and.bubble.right")
                    .frame(maxWidth: .infinity)
            }
            .buttonStyle(ChirpButtonStyle(kind: .primary))
            Button {
                showNewGroupDialog = true
            } label: {
                Label("新建群组", systemImage: "person.badge.plus")
                    .frame(maxWidth: .infinity)
            }
            .buttonStyle(ChirpButtonStyle(kind: .ghost))
        }
    }

    private var emptyState: some View {
        VStack(spacing: 6) {
            Text("还没有会话")
                .font(Theme.fontBodySemibold)
                .foregroundStyle(Theme.textSecondary)
            Text("发起新的私聊,或创建一个群组")
                .font(Theme.fontCaption)
                .foregroundStyle(Theme.textTertiary)
        }
        .frame(maxWidth: .infinity)
        .padding(.vertical, 28)
    }

    /// Grouped card section (draft 01): section label + card-style rows
    /// (dividers act as 1px border-soft).
    private func groupedSection(kind: SessionChannel.Kind, title: String) -> some View {
        Section {
            let rows = model.sessionSummaries.filter { $0.kind == kind }
            ForEach(rows, id: \.key) { session in
                NavigationLink(value: session.key) {
                    sessionRow(session)
                }
                .buttonStyle(.plain)
                .listRowBackground(Theme.surface)
                .listRowInsets(EdgeInsets(top: 4, leading: 0, bottom: 4, trailing: 0))
                .listRowSeparator(.hidden)
                .swipeActions(edge: .trailing) {
                    // Only offered on DM rows: a deleted group row is
                    // rebuilt by the roster bootstrap (ensureGroup) on the
                    // next refresh, so the delete is a no-op — group removal
                    // goes through the group panel's leave/kick path.
                    if session.kind == .dm {
                        Button(role: .destructive) {
                            model.deleteSessionTapped(key: session.key)
                        } label: {
                            Label("删除", systemImage: "trash")
                        }
                    }
                }
            }
            if rows.isEmpty {
                Text("暂无\(title)")
                    .font(Theme.fontCaption)
                    .foregroundStyle(Theme.textTertiary)
                    .listRowBackground(Color.clear)
                    .listRowSeparator(.hidden)
            }
        } header: {
            SectionLabel(text: title)
                .listRowBackground(Color.clear)
                .listRowInsets(EdgeInsets(top: 12, leading: 2, bottom: -2, trailing: 0))
        }
    }

    /// Row time (draft 01): HH:mm for today, MM-dd for earlier (same contract
    /// as the notification center).
    private func rowTime(_ stamp: Int64) -> String {
        let date = Date(timeIntervalSince1970: TimeInterval(stamp) / 1000)
        let fmt = DateFormatter()
        fmt.dateFormat = Calendar.current.isDateInToday(date) ? "HH:mm" : "MM-dd"
        return fmt.string(from: date)
    }

    private func sessionRow(_ session: SessionIndex.Summary) -> some View {
        HStack(spacing: 12) {
            AvatarView(label: model.sessionTitle(session), size: Theme.avatarMd)
            VStack(alignment: .leading, spacing: 2) {
                Text(model.sessionTitle(session))
                    .font(Theme.fontBodySemibold)
                    .foregroundStyle(Theme.textPrimary)
                    .lineLimit(1)
                Text(session.lastMessage)
                    .font(Theme.fontSecondary)
                    .foregroundStyle(Theme.textSecondary)
                    .lineLimit(1)
            }
            Spacer(minLength: 8)
            VStack(alignment: .trailing, spacing: 6) {
                Text(rowTime(session.lastTimestamp))
                    .font(Theme.fontMeta)
                    .foregroundStyle(Theme.textTertiary)
                if session.unread > 0 {
                    Text("\(session.unread)")
                        .font(Theme.fontMeta)
                        .foregroundStyle(.white)
                        .padding(.horizontal, 7)
                        .padding(.vertical, 3)
                        .background(Capsule().fill(Theme.accent))
                }
            }
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 8)
        .contentShape(Rectangle())
    }
}

#Preview {
    SessionsView().environmentObject(AppModel())
}
