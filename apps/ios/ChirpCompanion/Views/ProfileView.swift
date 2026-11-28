import ChirpAppCore
import SwiftUI
import UIKit

/// 我的(05 稿 token 化):72 头像个人卡 + ID 复制 + 在线设备入口 +
/// 设置列表(通知/词库过滤只读态/深色模式注记/关于)+ 退出登录二次确认。
/// 深色是规范态、浅色未实现(§6 默认),开关不伪造;词库过滤由服务端
/// 下发,本端只读展示词条数,不虚构本地开关。
struct ProfileView: View {
    @EnvironmentObject var model: AppModel
    @Environment(\.dismiss) private var dismiss
    @State private var showNotifications = false
    @State private var showDevices = false
    @State private var confirmLogout = false

    private var wordCount: Int {
        model.service?.wordFilterCount ?? 0
    }

    private var online: Bool {
        model.service?.connectionState == .connected
    }

    var body: some View {
        NavigationStack {
            List {
                profileCard
                    .listRowBackground(Color.clear)
                    .listRowInsets(EdgeInsets(top: 4, leading: 0, bottom: 12, trailing: 0))
                    .listRowSeparator(.hidden)

                Section {
                    Button {
                        showNotifications = true
                    } label: {
                        SettingsRow(
                            icon: "bell", title: "通知设置",
                            detail: "未读 \(model.feedUnreadCount)")
                    }
                    .buttonStyle(.plain)
                    Button {
                        model.loadRegisteredDevices()
                        showDevices = true
                    } label: {
                        SettingsRow(
                            icon: "laptopcomputer.and.iphone", title: "在线设备",
                            detail: "\(model.registeredDevices.count) 台已登记")
                    }
                    .buttonStyle(.plain)
                } header: {
                    sectionHeader("设置")
                }

                Section {
                    HStack(spacing: 12) {
                        Image(systemName: "text.badge.checkmark")
                            .font(.system(size: 16))
                            .foregroundStyle(Theme.textSecondary)
                            .frame(width: 24)
                        VStack(alignment: .leading, spacing: 2) {
                            Text("词库过滤")
                                .font(Theme.fontBody)
                                .foregroundStyle(Theme.textPrimary)
                            Text(wordCount > 0 ? "已下发 \(wordCount) 词(服务端驱动)" : "未下发(服务端驱动)")
                                .font(Theme.fontCaption)
                                .foregroundStyle(Theme.textTertiary)
                        }
                    }
                    .padding(.horizontal, 14)
                    .padding(.vertical, 8)
                    HStack(spacing: 12) {
                        Image(systemName: "moon.fill")
                            .font(.system(size: 16))
                            .foregroundStyle(Theme.textSecondary)
                            .frame(width: 24)
                        VStack(alignment: .leading, spacing: 2) {
                            Text("深色模式")
                                .font(Theme.fontBody)
                                .foregroundStyle(Theme.textPrimary)
                            Text("深色为规范态,浅色提案未实现")
                                .font(Theme.fontCaption)
                                .foregroundStyle(Theme.textTertiary)
                        }
                    }
                    .padding(.horizontal, 14)
                    .padding(.vertical, 8)
                    HStack(spacing: 12) {
                        Image(systemName: "info.circle")
                            .font(.system(size: 16))
                            .foregroundStyle(Theme.textSecondary)
                            .frame(width: 24)
                        VStack(alignment: .leading, spacing: 2) {
                            Text("关于")
                                .font(Theme.fontBody)
                                .foregroundStyle(Theme.textPrimary)
                            Text("Chirp 伴侣 · 开发模式(用户 ID 即 token)")
                                .font(Theme.fontCaption)
                                .foregroundStyle(Theme.textTertiary)
                        }
                    }
                    .padding(.horizontal, 14)
                    .padding(.vertical, 8)
                } header: {
                    sectionHeader("其他")
                }

                Section {
                    Button {
                        confirmLogout = true
                    } label: {
                        Text("退出登录")
                            .frame(maxWidth: .infinity)
                    }
                    .buttonStyle(ChirpButtonStyle(kind: .danger))
                    .listRowBackground(Color.clear)
                    .listRowSeparator(.hidden)
                }
            }
            .listStyle(.plain)
            .scrollContentBackground(.hidden)
            .background(Theme.bg)
            .navigationTitle("我的")
            .navigationBarTitleDisplayMode(.inline)
            .toolbarBackground(Theme.bg, for: .navigationBar)
            .toolbarBackground(.visible, for: .navigationBar)
            .toolbarColorScheme(.dark, for: .navigationBar)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("完成") { dismiss() }
                }
            }
            .sheet(isPresented: $showNotifications) { NotificationsView() }
            .sheet(isPresented: $showDevices) { DevicesView() }
            .confirmationDialog("退出登录?", isPresented: $confirmLogout, titleVisibility: .visible) {
                Button("退出登录", role: .destructive) {
                    model.logoutTapped()
                    dismiss()
                }
                Button("取消", role: .cancel) {}
            }
        }
    }

    private var profileCard: some View {
        HStack(spacing: 14) {
            AvatarView(label: model.currentUserId, size: Theme.avatarLg, ring: true)
                .overlay(alignment: .bottomTrailing) {
                    PresenceDot(isOnline: online)
                        .offset(x: -2, y: -2)
                }
            VStack(alignment: .leading, spacing: 4) {
                Text(model.currentUserId)
                    .font(Theme.fontTitle)
                    .foregroundStyle(Theme.textPrimary)
                    .lineLimit(1)
                HStack(spacing: 6) {
                    ChipText(text: online ? "在线" : "未连接", tone: online ? .live : .neutral)
                    Button {
                        UIPasteboard.general.string = model.currentUserId
                        model.toast = "用户 ID 已复制"
                    } label: {
                        Label("复制 ID", systemImage: "doc.on.doc")
                            .font(Theme.fontCaption)
                            .foregroundStyle(Theme.accentSoft)
                    }
                    .buttonStyle(.plain)
                }
            }
            Spacer(minLength: 0)
        }
        .padding(16)
        .chirpCard()
        .padding(.horizontal, 16)
    }

    private func sectionHeader(_ title: String) -> some View {
        SectionLabel(text: title)
            .listRowBackground(Color.clear)
            .listRowInsets(EdgeInsets(top: 12, leading: 2, bottom: -2, trailing: 0))
    }
}

private struct SettingsRow: View {
    let icon: String
    let title: String
    let detail: String

    var body: some View {
        HStack(spacing: 12) {
            Image(systemName: icon)
                .font(.system(size: 16))
                .foregroundStyle(Theme.textSecondary)
                .frame(width: 24)
            Text(title)
                .font(Theme.fontBody)
                .foregroundStyle(Theme.textPrimary)
            Spacer()
            Text(detail)
                .font(Theme.fontCaption)
                .foregroundStyle(Theme.textTertiary)
            Image(systemName: "chevron.right")
                .font(.system(size: 12))
                .foregroundStyle(Theme.textTertiary)
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 8)
        .contentShape(Rectangle())
        .listRowBackground(Theme.surface)
        .listRowInsets(EdgeInsets(top: 4, leading: 0, bottom: 4, trailing: 0))
        .listRowSeparator(.hidden)
    }
}

#Preview {
    ProfileView().environmentObject(AppModel())
}
