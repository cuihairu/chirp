import ChirpAppCore
import UIKit
import UserNotifications

/// Remote notification bridge: a static pipe between the system
/// registration callbacks (UIApplicationDelegate) and the registration
/// initiator (AppModel) — under the SwiftUI lifecycle the delegate is held
/// by @UIApplicationDelegateAdaptor and callbacks arrive on arbitrary
/// threads; offer is thread-safe and late arrivals (after timeout) are
/// dropped automatically.
///
/// P5 adds UNUserNotificationCenterDelegate: foreground presentation
/// verdicts and tap deep-links both cross this same bridge.
/// UNUserNotificationCenter callbacks arrive on a background thread, so all
/// business reads/writes hop to the main actor via `Task { @MainActor }`
/// (AppModel is @MainActor).
final class AppDelegate: NSObject, UIApplicationDelegate, UNUserNotificationCenterDelegate {
    /// Source currently awaiting the APNs token; nil = nobody waiting, the
    /// system callback is dropped.
    static var tokenSink: AwaitedPushTokenSource?
    /// Business landing point for the notification surface (AppModel
    /// attaches itself; weak so lifetime is not extended); nil = nowhere to
    /// deliver.
    static weak var model: AppModel?

    func application(
        _ application: UIApplication,
        didFinishLaunchingWithOptions launchOptions: [UIApplication.LaunchOptionsKey: Any]? = nil
    ) -> Bool {
        // Foreground presentation and tap deep-links must go through this
        // delegate: without it foreground always shows banners and taps
        // carry no deep link (willPresent/didReceive never get called).
        UNUserNotificationCenter.current().delegate = self
        return true
    }

    func application(
        _ application: UIApplication,
        didRegisterForRemoteNotificationsWithDeviceToken deviceToken: Data
    ) {
        // APNs device token → hex string (the usual contract on the
        // server/herald side).
        let token = deviceToken.map { String(format: "%02x", $0) }.joined()
        Self.tokenSink?.offer(token)
    }

    func application(
        _ application: UIApplication,
        didFailToRegisterForRemoteNotificationsWithError error: Error
    ) {
        // Simulator lacks the aps-environment entitlement, device has no
        // push certificate configured, etc.: fall back to an empty token.
        Self.tokenSink?.offer(nil)
    }

    // MARK: - UNUserNotificationCenterDelegate

    /// Foreground arrival: no banner when the user is viewing that
    /// conversation, otherwise present as usual (same as the web ChatPage).
    /// The verdict reads activeChannel on the main thread; completionHandler
    /// may be called asynchronously, so reply after hopping to main.
    /// Unroutable pushes still present (only navigation is skipped — better
    /// to show too much than miss one).
    func userNotificationCenter(
        _ center: UNUserNotificationCenter,
        willPresent notification: UNNotification,
        withCompletionHandler completionHandler: @escaping (UNNotificationPresentationOptions) -> Void
    ) {
        let route = PushRouteParser.route(from: notification.request.content.userInfo)
        Task { @MainActor in
            let active = AppDelegate.model?.activeChannel?.key
            let present = PushForegroundPolicy.shouldPresent(
                activeChannelKey: active, routeChannelKey: route?.channelKey)
            completionHandler(present ? [.banner, .sound] : [])
        }
    }

    /// Tap: decode the conversation key from chirp_data and hand it to
    /// AppModel for deep-linking (staged first if logged out, applied after
    /// successful login); taps that cannot be routed skip navigation and
    /// just launch the app as usual.
    func userNotificationCenter(
        _ center: UNUserNotificationCenter,
        didReceive response: UNNotificationResponse,
        withCompletionHandler completionHandler: @escaping () -> Void
    ) {
        if let route = PushRouteParser.route(from: response.notification.request.content.userInfo) {
            let key = route.channelKey
            Task { @MainActor in
                AppDelegate.model?.handlePushTap(channelKey: key)
            }
        }
        completionHandler()
    }
}
