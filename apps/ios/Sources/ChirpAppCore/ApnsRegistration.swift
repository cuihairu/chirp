import ChirpProtos
import ChirpProtocol
import Foundation

/// A waiter for the APNs token (mirrors the Android blueprint
/// FirebaseTokenSource's 10s-cap semantics): the system
/// didRegisterForRemoteNotifications callback may arrive before or after
/// registration starts; an early offer() is cached, and if fetchToken()
/// runs before it arrives the call suspends to wait — a timeout always
/// degrades to nil (aligned with dart's device_api: register even with an
/// empty token, push degrades to server-side log delivery). The callback
/// fires exactly once; late offers (after timeout) are dropped.
public final class AwaitedPushTokenSource: PushTokenSource {
    private let lock = NSLock()
    private let timeoutMs: Int64
    private let scheduler: Scheduler
    private var offered: String?
    private var offeredFlag = false
    private var waiter: ((String?) -> Void)?
    private var done = false

    public init(timeoutMs: Int64 = 10_000, scheduler: Scheduler = DispatchScheduler()) {
        self.timeoutMs = timeoutMs
        self.scheduler = scheduler
    }

    /// Called by the shell on the system callback thread (token=nil means
    /// registration failed).
    public func offer(_ token: String?) {
        let deliver: ((String?) -> Void)?
        lock.lock()
        defer { lock.unlock() }
        if done {
            return  // timeout already degraded; drop the late system callback
        }
        if let waiter = self.waiter {
            deliver = waiter
            self.waiter = nil
            done = true
        } else {
            offered = token
            offeredFlag = true
            deliver = nil
        }
        deliver?(token)
    }

    public func fetchToken(onResult: @escaping (String?) -> Void) throws {
        lock.lock()
        if offeredFlag {
            let token = offered
            lock.unlock()
            onResult(token)
            return
        }
        waiter = onResult
        lock.unlock()
        scheduler.post(delayMs: timeoutMs) { [weak self] in
            guard let self = self else { return }
            let fire: ((String?) -> Void)?
            self.lock.lock()
            if !self.done {
                fire = self.waiter
                self.waiter = nil
                self.done = true
            } else {
                fire = nil
            }
            self.lock.unlock()
            fire?(nil)
        }
    }
}

/// Device-plane (app_gateway WS 5201) registration service: connect →
/// device-plane LOGIN (sdk_gateway's REGISTER_DEVICE guarded by
/// GetAuthenticatedSession, rejected when not logged in) → DeviceRegistrar
/// (platform="ios", token goes into the apns_token slot). UI-free inside
/// the package, testable on Linux with a fake transport.
public final class DevicePlaneService {
    public enum Event {
        case registered
        case rejected(Chirp_Common_ErrorCode)
        case failed(String)
    }

    public let userId: String
    public let gamePresence: GamePresenceIndex
    private let deviceId: String
    private let conn: ChatConnection
    private let registrar: DeviceRegistrar
    private let emit: (Event) -> Void
    private var stateBox: ConnState = .idle
    private let lock = NSLock()

    public var connectionState: ConnState {
        lock.lock()
        defer { lock.unlock() }
        return stateBox
    }

    public init(
        userId: String,
        deviceId: String,
        deviceUrl: String,
        appVersion: String = "",
        osVersion: @escaping () -> String = { "" },
        deviceName: @escaping () -> String = { "" },
        transportFactory: @escaping (String) -> WsTransport,
        scheduler: Scheduler = DispatchScheduler(),
        random: RandomSource = SystemRandomSource(),
        emit: @escaping (Event) -> Void
    ) {
        self.userId = userId
        gamePresence = GamePresenceIndex()
        self.deviceId = deviceId
        self.emit = emit
        conn = ChatConnection(
            url: deviceUrl, transportFactory: transportFactory,
            random: random, scheduler: scheduler)
        registrar = DeviceRegistrar(
            conn: conn,
            deviceId: { deviceId },
            appVersion: appVersion,
            osVersion: osVersion,
            deviceName: deviceName,
            platform: "ios",
            tokenSlot: .apns)
        _ = conn.onStateChange { [weak self] state in
            guard let self = self else { return }
            self.lock.lock()
            self.stateBox = state
            self.lock.unlock()
        }
    }

    /// connect → device-plane login (in dev the username is the token) →
    /// register the push target. A nil tokenSource or one that reports nil:
    /// register anyway with an empty token (degraded).
    public func register(tokenSource: (any PushTokenSource)? = nil)
        -> Promise<Chirp_Common_ErrorCode>
    {
        conn.connect().flatMap { [weak self] in
            guard let self = self else {
                return Promise<Chirp_Common_ErrorCode>.failed(
                    RequestError(.closed, message: "service released"))
            }
            return self.deviceLogin().flatMap { code in
                guard code == .ok else {
                    self.emit(.rejected(code))
                    return Promise<Chirp_Common_ErrorCode>.completed(code)
                }
                return self.registrar.register(userId: self.userId, pushToken: tokenSource)
                    .map { [weak self] registerCode in
                        guard let self = self else { return registerCode }
                        if registerCode == .ok {
                            self.emit(.registered)
                        } else {
                            self.emit(.rejected(registerCode))
                        }
                        return registerCode
                    }
            }
        }
    }

    private func deviceLogin() -> Promise<Chirp_Common_ErrorCode> {
        var request = Chirp_Auth_LoginRequest()
        request.token = userId  // in dev the username is the token, same contract as the chat plane
        request.deviceID = deviceId
        request.platform = "ios"
        return conn.request(spec: MsgSpecs.login, body: request).map { $0.code }
    }

    /// Registered-device list (GET_USER_DEVICES, P4b devices panel). The
    /// server pins user_id per session, so the id in the request is only
    /// nominal alignment. With the device plane disconnected it fails
    /// straight to a CLOSED terminal state — the shell degrades on this and
    /// does not reconnect (reconnect/registration are AppModel's business).
    public func loadDevices() -> Promise<Chirp_AppNotification_GetUserDevicesResponse> {
        guard connectionState == .connected else {
            return Promise<Chirp_AppNotification_GetUserDevicesResponse>.failed(
                RequestError(.closed, message: "device plane not connected"))
        }
        var request = Chirp_AppNotification_GetUserDevicesRequest()
        request.userID = userId
        return conn.request(spec: MsgSpecs.getUserDevices, body: request)
    }

    /// Game online-status plane (P4d, counterpart of the web
    /// game_presence_api.ts): GET_GAME_PRESENCE (an empty playerID = the
    /// session-pinned self) → toggle + game list. A failure degrades to
    /// unavailable, with no retry and no UI throw.
    public func refreshGamePresence() -> Promise<Chirp_Common_ErrorCode> {
        guard connectionState == .connected else {
            gamePresence.markUnavailable()
            return Promise<Chirp_Common_ErrorCode>.failed(
                RequestError(.closed, message: "device plane not connected"))
        }
        var request = Chirp_GameServerGateway_GetGamePresenceRequest()
        request.playerID = ""
        return conn.request(spec: MsgSpecs.getGamePresence, body: request)
            .handle { [weak self] resp, err in
                guard let self = self else {
                    return Chirp_Common_ErrorCode.internalError
                }
                guard err == nil, let resp = resp, resp.code == .ok else {
                    self.gamePresence.markUnavailable()
                    return resp?.code ?? .internalError
                }
                self.gamePresence.apply(.init(
                    enabled: resp.enabled,
                    gameIds: resp.entries.map { $0.gameID }))
                return resp.code
            }
    }

    /// Toggle flip: on success echo locally first, then verify with a pull
    /// (the server is authoritative; same as the web).
    public func setGamePresenceEnabled(_ enabled: Bool)
        -> Promise<Chirp_Common_ErrorCode>
    {
        guard connectionState == .connected else {
            gamePresence.markUnavailable()
            return Promise<Chirp_Common_ErrorCode>.failed(
                RequestError(.closed, message: "device plane not connected"))
        }
        let request = Chirp_GameServerGateway_SetGamePresenceEnabledRequest.with {
            $0.playerID = ""
            $0.enabled = enabled
        }
        return conn.request(spec: MsgSpecs.setGamePresenceEnabled, body: request)
            .flatMap { [weak self] resp -> Promise<Chirp_Common_ErrorCode> in
                guard let self = self else {
                    return Promise<Chirp_Common_ErrorCode>.completed(resp.code)
                }
                guard resp.code == .ok else {
                    return Promise<Chirp_Common_ErrorCode>.completed(resp.code)
                }
                self.gamePresence.setEnabled(enabled)
                return self.refreshGamePresence()
            }
    }

    /// Disconnect the device plane; idempotent.
    public func shutdown() {
        conn.disconnect()
    }
}
