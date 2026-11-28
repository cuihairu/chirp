import Foundation

/// Game online-status mirror (P4d, same semantics as the web's
/// game_presence_api.ts): goes over the device plane (5201) and holds only
/// the toggle + game list — bindings are the game side's business; the
/// companion is read-only. A plane failure marks it unavailable and the UI
/// degrades by hiding (same as the web).
public final class GamePresenceIndex {
    public struct State: Equatable {
        public var enabled: Bool
        /// Game IDs with presence (enabled && bound; always empty when
        /// disabled).
        public var gameIds: [String]

        public init(enabled: Bool = false, gameIds: [String] = []) {
            self.enabled = enabled
            self.gameIds = gameIds
        }
    }

    private let lock = NSLock()
    private var stateBox = State()
    private var unavailableBox = false

    public init() {}

    /// Swap in a GET_GAME_PRESENCE response.
    public func apply(_ state: State) {
        lock.lock()
        stateBox = state
        unavailableBox = false
        lock.unlock()
    }

    /// Local echo of the toggle (after SET_GAME_PRESENCE_ENABLED succeeds,
    /// before the verification pull).
    public func setEnabled(_ enabled: Bool) {
        lock.lock()
        stateBox.enabled = enabled
        if !enabled { stateBox.gameIds = [] }
        unavailableBox = false
        lock.unlock()
    }

    /// Plane failure: data is untrustworthy, so the UI degrades.
    public func markUnavailable() {
        lock.lock()
        unavailableBox = true
        lock.unlock()
    }

    // ---- Read surface ------------------------------------------------------------

    public func state() -> State {
        lock.lock()
        defer { lock.unlock() }
        return stateBox
    }

    public func unavailable() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return unavailableBox
    }
}
