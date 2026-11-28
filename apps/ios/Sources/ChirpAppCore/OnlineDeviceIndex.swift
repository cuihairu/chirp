import ChirpProtos
import Foundation

/// Multi-device online data plane (P4b, same semantics as the web's
/// online_devices_store): other online sessions for this account, keyed by
/// platform — a re-login on the same platform takes over the previous
/// session, at most one slot per platform; offline entries are kept
/// (last-seen shape) and not deleted. The login response's initial list
/// (the server already excludes this session) and the
/// DEVICES_PRESENCE_NOTIFY increments go through the same apply.
public final class OnlineDeviceIndex {
    public struct Entry: Equatable {
        public let platform: String
        public let deviceId: String
        public let online: Bool
        /// Local arrival time of the last event for this platform (ms).
        public let atMs: Int64

        public init(platform: String, deviceId: String, online: Bool, atMs: Int64) {
            self.platform = platform
            self.deviceId = deviceId
            self.online = online
            self.atMs = atMs
        }
    }

    private let lock = NSLock()
    private var byPlatform: [String: Entry] = [:]

    public init() {}

    /// A single online event (one member of a login list or notify batch).
    public func apply(_ presence: Chirp_Auth_DevicePresence, nowMs: Int64) {
        let key = presence.platform.isEmpty ? "default" : presence.platform
        let entry = Entry(
            platform: key, deviceId: presence.deviceID,
            online: presence.online, atMs: nowMs)
        lock.lock()
        byPlatform[key] = entry
        lock.unlock()
    }

    public func apply(_ presences: [Chirp_Auth_DevicePresence], nowMs: Int64) {
        for presence in presences { apply(presence, nowMs: nowMs) }
    }

    /// Display list (lexicographic by platform, same as the web's
    /// onlineDevicesOf).
    public func entries() -> [Entry] {
        lock.lock()
        defer { lock.unlock() }
        return byPlatform.values.sorted { $0.platform < $1.platform }
    }

    /// Account switch/logout: discard the whole old account's mirror.
    public func reset() {
        lock.lock()
        byPlatform = [:]
        lock.unlock()
    }
}
