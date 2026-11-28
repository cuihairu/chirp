import ChirpAppCore
import ChirpProtocol
import ChirpProtos
import UIKit
import UserNotifications

/// Devices / party / voice / game-status planes (P3/P4d): push registration,
/// auxiliary-plane lifecycle, and party/voice/game-status actions. Split off
/// as an AppModel extension (a pure move); state fields and the login/event
/// orchestration remain in AppModel.swift.
@MainActor
extension AppModel {
    // ---- Device plane push registration (P3) -----------------------------------

    /// After successful login: request notification authorization + start
    /// APNs token registration (the token crosses the AppDelegate bridge into
    /// AwaitedPushTokenSource), then connect to the device plane and complete
    /// RegisterDevice — missing entitlement / authorization denied / system
    /// callback failure all fall back to an empty-token registration (the
    /// device list is still registered and push degrades to server-side log
    /// delivery, matching Android's nopush stance).
    func startDeviceRegistration() {
        guard let host = loginHost, let service = service else { return }
        let userId = service.userId
        requestNotificationAuthorization()
        let tokenSource = AwaitedPushTokenSource()
        AppDelegate.tokenSink = tokenSource
        let plane = DevicePlaneService(
            userId: userId,
            deviceId: deviceId,
            deviceUrl: host.deviceUrl.absoluteString,
            osVersion: { ProcessInfo.processInfo.operatingSystemVersionString },
            deviceName: { UIDevice.current.name },
            transportFactory: { DarwinWsTransport(url: $0) },
            emit: { [weak self] event in
                Task { @MainActor in self?.handleDeviceEvent(event) }
            })
        devicePlane = plane
        plane.register(tokenSource: tokenSource).onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self, self.devicePlane === plane else { return }
                // The normal terminal path goes through an Event; this only
                // backs up a connection-layer failure.
                if case .failure(let err) = outcome {
                    self.toast = "设备面连接失败:\(err.localizedDescription)"
                }
            }
        }
    }

    private func handleDeviceEvent(_ event: DevicePlaneService.Event) {
        switch event {
        case .registered:
            toast = "设备已登记(推送目标:APNs token 或降级日志投递)"
            // Draft-04 notification feed system row: the registration
            // succeeded (degraded to log delivery when credentials are not
            // in place).
            addFeed(
                NotifItem(
                    kind: .system,
                    title: "推送设备已登记",
                    body: "APNs token 或降级日志投递",
                    timeMs: Int64(Date().timeIntervalSince1970 * 1000)))
            loadRegisteredDevices()
            // game_presence and push share the device plane: once the plane
            // is ready, fetch the toggle and list for the first time.
            loadGamePresence()
        case .rejected(let code):
            toast = "设备注册被拒:\(codeName(code))"
        case .failed(let reason):
            toast = "设备注册失败:\(reason)"
        }
    }

    /// Registered-device list for the device panel (P4b): fetched once the
    /// device plane is ready; refreshable when the panel opens. On failure
    /// the fallback text is shown and the panel still opens (online-endpoint
    /// data comes from the chat plane and is unaffected).
    func loadRegisteredDevices() {
        guard let plane = devicePlane else {
            devicesPanelNotice = "设备面未就绪(注册未完成或已断开)"
            return
        }
        plane.loadDevices().onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self else { return }
                switch outcome {
                case .success(let resp):
                    if resp.code == .ok {
                        self.registeredDevices = resp.devices
                        self.devicesPanelNotice =
                            resp.devices.isEmpty ? "尚无注册设备" : nil
                    } else {
                        self.devicesPanelNotice = "设备清单拉取被拒:\(self.codeName(resp.code))"
                    }
                case .failure(let err):
                    self.devicesPanelNotice = "设备清单拉取失败:\(err.localizedDescription)"
                }
            }
        }
    }

    private func requestNotificationAuthorization() {
        UNUserNotificationCenter.current().requestAuthorization(options: [.alert, .sound, .badge]) {
            _, _ in
            // Start remote notification registration regardless of
            // authorization: authorization only affects presentation; the
            // token is fetched either way.
            DispatchQueue.main.async {
                UIApplication.shared.registerForRemoteNotifications()
            }
        }
    }

    // ---- Party / voice / game-status planes (P4d) ----------------------------

    /// After successful login, start the party and voice auxiliary planes in
    /// parallel; game_presence reuses the device plane (first fetched in the
    /// registration-complete event). Any plane failing degrades silently —
    /// the panel still opens with empty data and a banner note.
    func startAuxiliaryPlanes() {
        guard let host = loginHost, let service = service else { return }
        let userId = service.userId

        let party = PartyPlaneService(
            userId: userId,
            partyUrl: host.partyUrl.absoluteString,
            transportFactory: { DarwinWsTransport(url: $0) },
            emit: { [weak self] event in
                Task { @MainActor in self?.handlePartyEvent(event) }
            })
        partyPlane = party
        party.login().onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self, self.partyPlane === party else { return }
                if case .failure(let err) = outcome {
                    self.planesNotice = "组队面连接失败:\(err.localizedDescription)"
                }
            }
        }

        let voice = VoicePlaneService(
            userId: userId,
            voiceUrl: host.voiceUrl.absoluteString,
            transportFactory: { DarwinWsTransport(url: $0) },
            emit: { [weak self] event in
                Task { @MainActor in self?.handleVoiceEvent(event) }
            })
        voicePlane = voice
        voice.login().onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self, self.voicePlane === voice else { return }
                if case .failure(let err) = outcome {
                    self.planesNotice = "语音面连接失败:\(err.localizedDescription)"
                }
            }
        }
    }

    /// Panel refresh button: re-pull snapshots for both planes (the full
    /// party table / re-claim the current voice room); if a plane is dead,
    /// start it again (planes started at login should not die before teardown
    /// — this is only a backstop).
    func refreshAuxiliaryPlanes() {
        if partyPlane == nil || voicePlane == nil {
            startAuxiliaryPlanes()
            return
        }
        partyPlane?.fetchMyParty().onComplete { [weak self] _ in
            Task { @MainActor in self?.rebuildPartyMirrors() }
        }
        voicePlane?.restoreRoom().onComplete { [weak self] _ in
            Task { @MainActor in self?.rebuildVoiceMirror() }
        }
    }

    private func handlePartyEvent(_ event: PartyPlaneService.Event) {
        switch event {
        case .loggedIn:
            rebuildPartyMirrors()
        case .rejected(let code):
            planesNotice = "组队面登录被拒:\(codeName(code))"
        case .failed(let reason):
            planesNotice = "组队面失败:\(reason)"
        case .changed:
            rebuildPartyMirrors()
        }
    }

    private func handleVoiceEvent(_ event: VoicePlaneService.Event) {
        switch event {
        case .loggedIn:
            rebuildVoiceMirror()
        case .rejected(let code):
            planesNotice = "语音面登录被拒:\(codeName(code))"
        case .failed(let reason):
            planesNotice = "语音面失败:\(reason)"
        case .changed:
            rebuildVoiceMirror()
        }
    }

    /// Index → @Published view mirror.
    private func rebuildPartyMirrors() {
        let invites = partyPlane?.party.invites() ?? []
        // Invitation arrival (draft-04 notification feed): dedupe by
        // inviteId, only record new arrivals; once an invite is handled and
        // dequeued it is removed from seen, so a server resend of the same
        // id can alert again.
        for invite in invites where !feedSeenInvites.contains(invite.inviteId) {
            feedSeenInvites.insert(invite.inviteId)
            addFeed(
                NotifItem(
                    kind: .party,
                    title: "组队邀请 · \(invite.fromUserId)",
                    body: invite.partyId.isEmpty ? "邀请你加入队伍" : "邀请你加入队伍 \(invite.partyId)",
                    timeMs: Int64(Date().timeIntervalSince1970 * 1000)))
        }
        feedSeenInvites = feedSeenInvites.filter { id in invites.contains { $0.inviteId == id } }
        partySnapshot = partyPlane?.party.party()
        partyInvites = invites
    }

    private func rebuildVoiceMirror() {
        voiceRoom = voicePlane?.roomIndex.room()
    }

    // ---- Party actions -------------------------------------------------------

    func createPartyTapped() {
        guard let plane = partyPlane else { return }
        plane.createParty().onComplete { [weak self] outcome in
            Task { @MainActor in self?.reportPlaneCode(outcome, ok: "组队已创建") }
        }
    }

    func inviteToPartyTapped(targetUserId: String) {
        let target = targetUserId.trimmingCharacters(in: .whitespaces)
        guard !target.isEmpty, let plane = partyPlane else { return }
        plane.invite(targetUserId: target).onComplete { [weak self] outcome in
            Task { @MainActor in self?.reportPlaneCode(outcome, ok: "已向 \(target) 发出组队邀请") }
        }
    }

    func respondToPartyInviteTapped(inviteId: String, accept: Bool) {
        guard let plane = partyPlane else { return }
        let promise = accept
            ? plane.acceptInvite(inviteId: inviteId)
            : plane.declineInvite(inviteId: inviteId)
        promise.onComplete { [weak self] outcome in
            Task { @MainActor in self?.reportPlaneCode(outcome, ok: accept ? "已入队" : "已拒绝邀请") }
        }
    }

    func leavePartyTapped() {
        guard let plane = partyPlane else { return }
        plane.leaveParty().onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self else { return }
                switch outcome {
                case .success(true):
                    self.toast = "已退队(队伍随之解散)"
                case .success(false):
                    self.toast = "已退队"
                case .failure(let err):
                    self.toast = "退队失败:\(err.localizedDescription)"
                }
            }
        }
    }

    /// Ready toggle (member surface; leader actions go through kick/transfer
    /// and are shown/hidden in the panel based on the snapshot's leader
    /// position — only the two high-frequency actions, ready and leave, live
    /// here).
    func togglePartyReadyTapped() {
        guard let plane = partyPlane else { return }
        let next = !(plane.party.selfMember(userId: currentUserId)?.ready ?? false)
        plane.setReady(next).onComplete { [weak self] outcome in
            Task { @MainActor in self?.reportPlaneCode(outcome, ok: next ? "已就绪" : "已取消就绪") }
        }
    }

    // ---- Voice room actions --------------------------------------------------

    func createVoiceRoomTapped(name: String) {
        guard let plane = voicePlane else { return }
        plane.createRoom(roomName: name).onComplete { [weak self] outcome in
            Task { @MainActor in self?.reportPlaneCode(outcome, ok: "语音房间已创建") }
        }
    }

    func joinVoiceRoomTapped(roomId: String) {
        let room = roomId.trimmingCharacters(in: .whitespaces)
        guard !room.isEmpty, let plane = voicePlane else { return }
        plane.joinRoom(roomId: room).onComplete { [weak self] outcome in
            Task { @MainActor in self?.reportPlaneCode(outcome, ok: "已进入语音房间") }
        }
    }

    func leaveVoiceRoomTapped() {
        guard let plane = voicePlane else { return }
        plane.leaveRoom().onComplete { [weak self] outcome in
            Task { @MainActor in
                guard let self = self else { return }
                switch outcome {
                case .success(true):
                    self.toast = "已离开语音房间"
                case .success(false):
                    self.toast = "不在语音房间内"
                case .failure(let err):
                    self.toast = "退房失败:\(err.localizedDescription)"
                }
            }
        }
    }

    func toggleVoiceMuteTapped() {
        guard let plane = voicePlane,
            let me = plane.roomIndex.room()?.participants.first(where: {
                $0.userId == plane.userId
            })
        else { return }
        let next = !(me.muted ?? false)
        plane.setMute(next).onComplete { [weak self] outcome in
            Task { @MainActor in self?.reportPlaneCode(outcome, ok: next ? "已闭麦" : "已开麦") }
        }
    }

    func toggleVoiceDeafenTapped() {
        guard let plane = voicePlane,
            let me = plane.roomIndex.room()?.participants.first(where: {
                $0.userId == plane.userId
            })
        else { return }
        let next = !(me.deafened ?? false)
        plane.setDeafen(next).onComplete { [weak self] outcome in
            Task { @MainActor in self?.reportPlaneCode(outcome, ok: next ? "已关听" : "已开听") }
        }
    }

    // ---- Game online-status actions ------------------------------------------

    /// Fetch the toggle and game list when the panel opens / pulls to
    /// refresh; failure degrades to nil.
    func loadGamePresence() {
        guard let plane = devicePlane else {
            gamePresenceState = nil
            return
        }
        plane.refreshGamePresence().onComplete { [weak self] _ in
            Task { @MainActor in
                guard let self = self, let plane = self.devicePlane else { return }
                self.gamePresenceState =
                    plane.gamePresence.unavailable() ? nil : plane.gamePresence.state()
            }
        }
    }

    func setGamePresenceEnabledTapped(_ enabled: Bool) {
        guard let plane = devicePlane else { return }
        plane.setGamePresenceEnabled(enabled).onComplete { [weak self] _ in
            Task { @MainActor in
                guard let self = self, let plane = self.devicePlane else { return }
                self.gamePresenceState =
                    plane.gamePresence.unavailable() ? nil : plane.gamePresence.state()
                if enabled && self.gamePresenceState?.enabled != true {
                    self.toast = "游戏状态开关未生效"
                }
            }
        }
    }

    /// Uniform receipt for auxiliary-plane requests: the ok string is shown
    /// only when the action's semantics are worth prompting about.
    private func reportPlaneCode(
        _ outcome: Promise<Chirp_Common_ErrorCode>.Outcome, ok: String
    ) {
        switch outcome {
        case .success(let code) where code == .ok:
            toast = ok
        case .success(let code):
            toast = "操作被拒:\(codeName(code))"
        case .failure(let err):
            toast = "操作失败:\(err.localizedDescription)"
        }
    }
}
