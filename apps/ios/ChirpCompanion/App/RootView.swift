import SwiftUI

/// Root switch: login surface ↔ conversation list surface; the connection
/// banner is layered above both states (tokenized per the 04/05 drafts:
/// banner surface-3 / three text tiers, toast capsule surface+outline+primary
/// text).
struct RootView: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        VStack(spacing: 0) {
            if let banner = model.connectionBanner {
                Text(banner)
                    .font(Theme.fontCaption)
                    .foregroundStyle(Theme.textSecondary)
                    .frame(maxWidth: .infinity)
                    .padding(.vertical, 6)
                    .padding(.horizontal, 14)
                    .background(Theme.surface3)
                    .overlay(alignment: .bottom) {
                        Rectangle()
                            .fill(Theme.borderSoft)
                            .frame(height: 1)
                    }
            }
            if model.phase.isloggedIn {
                SessionsView()
            } else {
                LoginView()
            }
        }
        .background(Theme.bg)
        .overlay(alignment: .bottom) {
            if let toast = model.toast {
                Text(toast)
                    .font(Theme.fontSecondary)
                    .foregroundStyle(Theme.textPrimary)
                    .padding(.horizontal, 16)
                    .padding(.vertical, 10)
                    .background(
                        Capsule()
                            .fill(Theme.surface)
                            .overlay(
                                Capsule().strokeBorder(Theme.border, lineWidth: 1)
                            )
                    )
                    .padding(.bottom, 12)
                    .task {
                        // Transient toast clears itself after 2.5s; a new
                        // toast rebuilds the task and restarts the timer.
                        try? await Task.sleep(nanoseconds: 2_500_000_000)
                        if model.toast == toast { model.toast = nil }
                    }
            }
        }
    }
}

#Preview {
    RootView().environmentObject(AppModel())
}
