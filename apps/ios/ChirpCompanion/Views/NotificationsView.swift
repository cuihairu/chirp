import ChirpAppCore
import SwiftUI

/// 通知中心(04 稿 token 化):今天/更早分组的实时 feed + 全部已读 +
/// 推送设置说明。协议面无服务端通知历史——feed 自本次登录起算,登出即清,
/// 页脚如实注记;APNs 真投递需用户凭据(外部前置,不在此伪装修开关)。
struct NotificationsView: View {
    @EnvironmentObject var model: AppModel
    @Environment(\.dismiss) private var dismiss

    private var todayItems: [NotifItem] {
        model.notificationFeed.filter { Calendar.current.isDateInToday(itemDate($0)) }
    }

    private var earlierItems: [NotifItem] {
        model.notificationFeed.filter { !Calendar.current.isDateInToday(itemDate($0)) }
    }

    var body: some View {
        NavigationStack {
            List {
                if model.notificationFeed.isEmpty {
                    emptyState
                        .listRowBackground(Color.clear)
                        .listRowSeparator(.hidden)
                } else {
                    feedSection("今天", items: todayItems)
                    feedSection("更早", items: earlierItems)
                }
                pushNoteSection
            }
            .listStyle(.plain)
            .scrollContentBackground(.hidden)
            .background(Theme.bg)
            .navigationTitle("通知")
            .navigationBarTitleDisplayMode(.inline)
            .toolbarBackground(Theme.bg, for: .navigationBar)
            .toolbarBackground(.visible, for: .navigationBar)
            .toolbarColorScheme(.dark, for: .navigationBar)
            .toolbar {
                ToolbarItem(placement: .topBarTrailing) {
                    Button("全部已读") { model.markFeedRead() }
                        .font(Theme.fontSecondary)
                        .foregroundStyle(Theme.accentSoft)
                        .disabled(model.feedUnreadCount == 0)
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("完成") { dismiss() }
                }
            }
        }
    }

    private var emptyState: some View {
        VStack(spacing: 6) {
            Text("暂无通知")
                .font(Theme.fontBodySemibold)
                .foregroundStyle(Theme.textSecondary)
            Text("收到消息/好友申请/组队邀请后,这里会实时出现")
                .font(Theme.fontCaption)
                .foregroundStyle(Theme.textTertiary)
                .multilineTextAlignment(.center)
        }
        .frame(maxWidth: .infinity)
        .padding(.vertical, 28)
    }

    @ViewBuilder
    private func feedSection(_ title: String, items: [NotifItem]) -> some View {
        if !items.isEmpty {
            Section {
                ForEach(Array(items.enumerated()), id: \.element.id) { index, item in
                    row(item, unread: index < model.feedUnreadCount)
                }
            } header: {
                SectionLabel(text: title)
                    .listRowBackground(Color.clear)
                    .listRowInsets(EdgeInsets(top: 12, leading: 2, bottom: -2, trailing: 0))
            }
        }
    }

    private func row(_ item: NotifItem, unread: Bool) -> some View {
        Button {
            open(item)
        } label: {
            HStack(alignment: .top, spacing: 10) {
                Image(systemName: icon(item.kind))
                    .font(.system(size: 16))
                    .foregroundStyle(tint(item.kind))
                    .frame(width: 28)
                VStack(alignment: .leading, spacing: 3) {
                    HStack(spacing: 6) {
                        Text(item.title)
                            .font(Theme.fontBodySemibold)
                            .foregroundStyle(Theme.textPrimary)
                            .lineLimit(1)
                        ChipText(text: kindLabel(item.kind), tone: chipTone(item.kind))
                    }
                    Text(item.body)
                        .font(Theme.fontSecondary)
                        .foregroundStyle(Theme.textSecondary)
                        .lineLimit(2)
                    Text(rowTime(item.timeMs))
                        .font(Theme.fontMeta)
                        .foregroundStyle(Theme.textTertiary)
                }
                Spacer(minLength: 0)
                if unread {
                    Circle()
                        .fill(Theme.accent)
                        .frame(width: 8, height: 8)
                        .padding(.top, 5)
                }
            }
            .padding(.horizontal, 14)
            .padding(.vertical, 8)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .listRowBackground(unread ? Theme.accentDim : Theme.surface)
        .listRowInsets(EdgeInsets(top: 4, leading: 0, bottom: 4, trailing: 0))
        .listRowSeparator(.hidden)
    }

    private var pushNoteSection: some View {
        Section {
            VStack(alignment: .leading, spacing: 6) {
                Text("推送设置")
                    .font(Theme.fontLabel)
                    .tracking(0.6)
                    .foregroundStyle(Theme.textTertiary)
                Text("本通知中心汇总本次登录起实时到达的消息/申请/邀请;服务端没有通知历史,登出即清。真实厂商推送需 APNs 凭据(外部前置),当前注册为降级日志投递。")
                    .font(Theme.fontCaption)
                    .foregroundStyle(Theme.textTertiary)
                    .fixedSize(horizontal: false, vertical: true)
            }
            .padding(.vertical, 4)
            .listRowBackground(Color.clear)
            .listRowSeparator(.hidden)
        } header: {
            SectionLabel(text: "说明")
                .listRowBackground(Color.clear)
                .listRowInsets(EdgeInsets(top: 12, leading: 2, bottom: -2, trailing: 0))
        }
    }

    private func open(_ item: NotifItem) {
        switch item.kind {
        case .message:
            guard let key = item.channelKey else { return }
            model.pendingChatKey = key
            dismiss()
        case .friend, .party:
            // 好友/组队面板从会话列表顶栏进入;这里先把请求发出去,
            // 落在列表层消费(与 Android EXTRA_TAB 同口径的替代路径)。
            model.notifTabRequest = item.kind == .friend ? .friends : .party
            dismiss()
        case .system:
            break
        }
    }

    private func itemDate(_ item: NotifItem) -> Date {
        Date(timeIntervalSince1970: TimeInterval(item.timeMs) / 1000)
    }

    private func rowTime(_ stamp: Int64) -> String {
        let date = Date(timeIntervalSince1970: TimeInterval(stamp) / 1000)
        let fmt = DateFormatter()
        fmt.dateFormat = Calendar.current.isDateInToday(date) ? "HH:mm" : "MM-dd HH:mm"
        return fmt.string(from: date)
    }

    private func icon(_ kind: NotifItem.Kind) -> String {
        switch kind {
        case .message: return "bubble.left"
        case .friend: return "person.badge.plus"
        case .party: return "person.3"
        case .system: return "gearshape"
        }
    }

    private func tint(_ kind: NotifItem.Kind) -> Color {
        switch kind {
        case .message: return Theme.accentSoft
        case .friend: return Theme.online
        case .party: return Theme.warn
        case .system: return Theme.textSecondary
        }
    }

    private func kindLabel(_ kind: NotifItem.Kind) -> String {
        switch kind {
        case .message: return "消息"
        case .friend: return "好友"
        case .party: return "组队"
        case .system: return "系统"
        }
    }

    private func chipTone(_ kind: NotifItem.Kind) -> ChipText.Tone {
        switch kind {
        case .message: return .game
        case .friend: return .live
        case .party: return .warn
        case .system: return .neutral
        }
    }
}

#Preview {
    NotificationsView().environmentObject(AppModel())
}
