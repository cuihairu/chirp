import SwiftUI
import UIKit

@main
struct ChirpCompanionApp: App {
    @StateObject private var model = AppModel()
    // Explicit type parameter + import UIKit: with only import SwiftUI, the
    // UIApplicationDelegate in the where clause is not visible at the use
    // site and inference degrades to DelegateType=NSObject.
    @UIApplicationDelegateAdaptor(AppDelegate.self) private var appDelegate

    var body: some Scene {
        WindowGroup {
            RootView()
                .environmentObject(model)
        }
    }
}
