import ChirpAppCore
import ChirpProtos
import SwiftUI

/// Chat window (key-addressed, shared by DM and group): this channel's
/// history plus real-time send/receive. Entering the page marks it read
/// (index + store). P4a: long-press bubble quick reactions, reaction chips,
/// typing banner, typing reports. P4e: "load earlier messages" paging at the
/// top (beforeTimestamp cursor), sender attribution lines for group
/// conversations, and a group-settings entry at the top right. Message
/// quoting (message quote P1, same as web/desktop): long-press "Reply"
/// attaches a quote and the quoted summary renders above the bubble
/// (resolvable only for messages already loaded locally; recalled or missing
/// from the list means "original message deleted or unavailable").
struct ChatView: View {
    @EnvironmentObject var model: AppModel
    let channelKey: String
    @State private var draft = ""
    @State private var replying: Chirp_Chat_ChatMessage?
    @State private var showGroupSettings = false
    @FocusState private var inputFocused: Bool

    private var isGroup: Bool {
        model.activeChannel?.kind == .group && model.activeChannel?.key == channelKey
    }

    var body: some View {
        VStack(spacing: 0) {
            messageList
            typingBanner
            replyPreview
            inputRow
        }
        .background(Theme.bg)
        .navigationTitle(model.chatTitle(forKey: channelKey))
        .navigationBarTitleDisplayMode(.inline)
        .toolbarBackground(Theme.bg, for: .navigationBar)
        .toolbarBackground(.visible, for: .navigationBar)
        .toolbarColorScheme(.dark, for: .navigationBar)
        .toolbar {
            if isGroup {
                ToolbarItem(placement: .topBarTrailing) {
                    Button { showGroupSettings = true } label: {
                        Image(systemName: "gearshape")
                    }
                    .accessibilityLabel("群设置")
                }
            }
        }
        .sheet(isPresented: $showGroupSettings) {
            if let groupId = model.activeChannel?.peerId {
                GroupSettingsView(groupId: groupId)
            }
        }
        .onAppear { model.openChat(key: channelKey) }
        .onDisappear { model.closeChat() }
    }

    private var messageList: some View {
        ScrollViewReader { proxy in
            ScrollView {
                LazyVStack(spacing: 6) {
                    if model.chatHasMore {
                        Button {
                            model.loadEarlierTapped()
                        } label: {
                            if model.chatHistoryLoading {
                                ProgressView()
                            } else {
                                Text("加载更早的消息")
                                    .font(Theme.fontSecondary)
                            }
                        }
                        .padding(.vertical, 6)
                        .disabled(model.chatHistoryLoading)
                    }
                    if model.chatMessages.isEmpty {
                        if model.chatHistoryLoading {
                            ProgressView().padding(.top, 40)
                        } else {
                            Text("暂无消息,发送第一条吧")
                                .font(Theme.fontSecondary)
                                .foregroundStyle(Theme.textTertiary)
                                .padding(.top, 40)
                        }
                    }
                    ForEach(Array(model.chatMessages.enumerated()), id: \.offset) { _, message in
                        bubble(message)
                            .id(messageOffset(message))
                    }
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 8)
            }
            .defaultScrollAnchor(.bottom)
            // Only follow the tail: the key is the last message — paging in
            // earlier history leaves the tail untouched (content unchanged),
            // and only a new arrival scrolls to the bottom (scrolling by
            // count would jump to the bottom spuriously during paging).
            .onChange(of: tailOffset) { _, newTail in
                guard let newTail else { return }
                withAnimation {
                    proxy.scrollTo(newTail, anchor: .bottom)
                }
            }
        }
    }

    /// Stable identity key: prefer the server messageId; for the sender's
    /// archived copy without an id, fall back to a content hash.
    private func messageOffset(_ message: Chirp_Chat_ChatMessage) -> String {
        message.messageID.isEmpty
            ? "local:\(message.senderID):\(message.content.hashValue)"
            : message.messageID
    }

    private var tailOffset: String? {
        model.chatMessages.last.map(messageOffset)
    }

    /// Attribution (shared by message rows / quote summaries / reply bar):
    /// group = group alias first (aliases snapshot, maintained on both paths
    /// by 2124; empty falls back to the ID, same as the web sender-name
    /// mapping; the revision number triggers re-render so changes take effect
    /// immediately); DM = "you" / the peer's id.
    private func displayName(_ uid: String) -> String {
        if isGroup {
            let alias = model.groupAlias(of: uid)
            return alias.isEmpty ? uid : alias
        }
        return uid == model.currentUserId ? "你" : uid
    }

    /// Quoted-message summary: resolvable only from the locally loaded list;
    /// recalled counts as invisible (same as the web).
    private func quotedSummary(id: String) -> (senderName: String, content: String)? {
        guard let src = model.chatMessages.first(where: { $0.messageID == id }),
            !src.isRecalled
        else { return nil }
        return (
            displayName(src.senderID),
            String(data: src.content, encoding: .utf8) ?? ""
        )
    }

    /// Quote block: left vertical rule + "Reply · attribution" + a
    /// two-line-clamped summary; unresolvable quotes show the placeholder
    /// line.
    @ViewBuilder
    private func quotedBlock(_ message: Chirp_Chat_ChatMessage, mine: Bool) -> some View {
        if !message.replyToMessageID.isEmpty {
            if let quoted = quotedSummary(id: message.replyToMessageID) {
                HStack(alignment: .top, spacing: 5) {
                    Rectangle()
                        .fill(mine ? Theme.accentSoft : Theme.textTertiary)
                        .frame(width: 2.5)
                    VStack(alignment: .leading, spacing: 1) {
                        Text("回复 · \(quoted.senderName)")
                            .font(Theme.fontMeta)
                            .fontWeight(.semibold)
                            .foregroundStyle(Theme.textSecondary)
                        Text(quoted.content)
                            .font(Theme.fontMeta)
                            .lineLimit(2)
                            .foregroundStyle(Theme.textSecondary)
                    }
                    Spacer(minLength: 0)
                }
                .frame(maxWidth: 260)
                .padding(.horizontal, 8)
            } else {
                Text("原消息已删除或不可见")
                    .font(Theme.fontMeta)
                    .foregroundStyle(Theme.textTertiary)
                    .frame(maxWidth: 260, alignment: .leading)
                    .padding(.horizontal, 8)
            }
        }
    }

    /// Bubble shape (draft 02): 18pt corners, with the bottom corner on each
    /// side tightened to 6 as the tail.
    private func bubbleShape(mine: Bool) -> some Shape {
        UnevenRoundedRectangle(
            cornerRadii: RectangleCornerRadii(
                topLeading: Theme.radiusBubble,
                bottomLeading: mine ? Theme.radiusBubble : Theme.radiusBubbleTail,
                bottomTrailing: mine ? Theme.radiusBubbleTail : Theme.radiusBubble,
                topTrailing: Theme.radiusBubble
            ),
            style: .continuous
        )
    }

    private func bubble(_ message: Chirp_Chat_ChatMessage) -> some View {
        let mine = message.senderID == model.currentUserId
        return VStack(alignment: mine ? .trailing : .leading, spacing: 2) {
            // Bubbles for other people's group messages carry a sender
            // attribution line (same as the web; in DMs it is obvious).
            if isGroup && !mine && !message.senderID.isEmpty {
                Text(displayName(message.senderID))
                    .font(Theme.fontMeta)
                    .foregroundStyle(Theme.textTertiary)
            }
            quotedBlock(message, mine: mine)
            HStack {
                if mine { Spacer(minLength: 48) }
                Text(String(data: message.content, encoding: .utf8) ?? "")
                    .font(Theme.fontBody)
                    .foregroundStyle(mine ? Color.white : Theme.textPrimary)
                    .padding(.horizontal, 13)
                    .padding(.vertical, 9)
                    .background(
                        mine ? Theme.accentStrong : Theme.surface2,
                        in: bubbleShape(mine: mine)
                    )
                if !mine { Spacer(minLength: 48) }
            }
            // The sender's local archived copy has no server id, so it
            // cannot be reacted to (the server accounts by messageID).
            if !message.messageID.isEmpty,
                let tallies = model.reactionSummaries[message.messageID],
                !tallies.isEmpty
            {
                reactionChips(tallies, messageId: message.messageID, mine: mine)
            }
        }
        .contextMenu {
            if !message.messageID.isEmpty {
                ForEach(QuickReactions.all, id: \.self) { emoji in
                    Button {
                        model.toggleReaction(messageId: message.messageID, emoji: emoji)
                    } label: {
                        Text(emoji)
                    }
                }
                // Recalled messages cannot be a quote source (same as the
                // web: the deleted state has no action row).
                if !message.isRecalled {
                    Button {
                        replying = message
                    } label: {
                        Label("回复", systemImage: "arrowshape.turn.up.left")
                    }
                }
            }
        }
    }

    /// Reaction chips: mine highlighted; tapping toggles (mine → remove;
    /// otherwise add).
    private func reactionChips(
        _ tallies: [ReactionIndex.Tally], messageId: String, mine: Bool
    ) -> some View {
        HStack(spacing: 4) {
            ForEach(tallies, id: \.emoji) { tally in
                Button {
                    model.toggleReaction(messageId: messageId, emoji: tally.emoji)
                } label: {
                    Text("\(tally.emoji) \(tally.count)")
                        .font(Theme.fontChip)
                        .foregroundStyle(tally.isMine ? Theme.accentSoft : Theme.textSecondary)
                        .padding(.horizontal, 8)
                        .padding(.vertical, 3)
                        .background(tally.isMine ? Theme.accentDim : Theme.surface2, in: Capsule())
                        .overlay(Capsule().strokeBorder(Theme.accent.opacity(0.4), lineWidth: 1))
                }
                .buttonStyle(.plain)
            }
            if mine { Spacer(minLength: 48) } else { Spacer(minLength: 0) }
        }
    }

    /// Typing banner (the TTL of 6s extinguishes it automatically; a stop
    /// notification extinguishes it immediately).
    private var typingBanner: some View {
        Group {
            if let first = model.typingPeers.first {
                HStack(spacing: 4) {
                    Text("\(first) 正在输入…")
                        .font(Theme.fontCaption)
                        .foregroundStyle(Theme.textSecondary)
                    Spacer()
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 2)
                .transition(.opacity)
            }
        }
    }

    /// Pending reply bar: quoted summary (degrades to the placeholder when
    /// the source is recalled/unresolvable) + cancel.
    @ViewBuilder
    private var replyPreview: some View {
        if let replying {
            let quoted = quotedSummary(id: replying.messageID)
            HStack(alignment: .top, spacing: 6) {
                Rectangle()
                    .fill(Theme.accent)
                    .frame(width: 2.5)
                VStack(alignment: .leading, spacing: 1) {
                    Text("回复 · \(quoted?.senderName ?? displayName(replying.senderID))")
                        .font(Theme.fontMeta)
                        .fontWeight(.semibold)
                        .foregroundStyle(Theme.textSecondary)
                    if let quoted {
                        Text(quoted.content)
                            .font(Theme.fontMeta)
                            .lineLimit(1)
                            .foregroundStyle(Theme.textSecondary)
                    } else {
                        Text("原消息已删除或不可见")
                            .font(Theme.fontMeta)
                            .foregroundStyle(Theme.textTertiary)
                    }
                }
                Spacer()
                Button {
                    self.replying = nil
                } label: {
                    Image(systemName: "xmark")
                        .font(Theme.fontMeta)
                        .foregroundStyle(Theme.textSecondary)
                }
                .accessibilityLabel("取消回复")
            }
            .padding(.horizontal, 12)
            .padding(.top, 8)
            // The reply bar merges into the bottom input dock (draft 02
            // inputbar): continuous surface with the top line drawn over it.
            .background(Theme.surface)
            .overlay(alignment: .top) {
                Rectangle().fill(Theme.borderSoft).frame(height: 1)
            }
        }
    }

    private var canSend: Bool {
        !draft.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
    }

    /// Input dock (draft 02 inputbar): continuous surface + border-soft top
    /// line, a 40pt capsule field (surface-2/border), and a 40pt round send
    /// button in accent with a white paper-plane.
    private var inputRow: some View {
        HStack(spacing: 8) {
            TextField("消息", text: $draft, axis: .vertical)
                .font(Theme.fontBody)
                .foregroundStyle(Theme.textPrimary)
                .lineLimit(1...4)
                .focused($inputFocused)
                .onSubmit(send)
                .onChange(of: draft) { _, newText in
                    model.draftChanged(newText)
                }
                .padding(.horizontal, 14)
                .padding(.vertical, 9)
                .background(Capsule().fill(Theme.surface2))
                .overlay(Capsule().strokeBorder(Theme.border, lineWidth: 1))
                .accessibilityLabel("消息输入框")
            Button(action: send) {
                Image(systemName: "paperplane.fill")
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(.white)
                    .frame(width: Theme.sendButton, height: Theme.sendButton)
                    .background(Circle().fill(Theme.accent))
            }
            .disabled(!canSend)
            .opacity(canSend ? 1 : 0.4)
            .accessibilityLabel("发送")
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 8)
        .background(Theme.surface)
        .overlay(alignment: .top) {
            // When the reply bar is shown it owns the top line; do not draw
            // a duplicate here.
            if replying == nil {
                Rectangle().fill(Theme.borderSoft).frame(height: 1)
            }
        }
    }

    private func send() {
        let content = draft.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !content.isEmpty else { return }
        let replyToMessageId = replying?.messageID ?? ""
        draft = ""
        replying = nil
        model.sendTapped(content: content, replyToMessageId: replyToMessageId)
        inputFocused = true
    }
}

#Preview {
    NavigationStack {
        ChatView(channelKey: "p:alice|bob")
    }
    .environmentObject(AppModel())
}
