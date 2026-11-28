import Foundation

/// APNs receive surface (P5): payload → navigable route + foreground
/// presentation verdict.
///
/// Server contract (reverse-read from `BuildAPNsPayload` /
/// `PushBridge::NotifyOffline`): custom data is flattened under the top-level
/// `chirp_data` key (`type` / `from_user_id` / `channel_id` /
/// `channel_type` / `message_id`); the `click_action` deep link only appears
/// in the PushNotificationRequest proto request surface, **not in the APNs
/// payload** — the deep link can only be reconstructed from chirp_data. Pure
/// function: the shell (AppDelegate) only hops threads, all the decision
/// logic lives here and is covered by `swift test`.
public enum PushRouteParser {
    /// Routable push kinds: only conversation messages deserve a deep link.
    /// `call` (voice call), `badge_update` (badge sync, notification_service.cc),
    /// and unknown types are never routed — tapping them has no conversation
    /// surface to open.
    public enum Kind: Equatable {
        case message
        case mention
    }

    /// One routable push: kind + session key ('p:a|b' / 'g:gid', isomorphic
    /// with `SessionChannel.key` and the web conversation key).
    public struct Route: Equatable {
        public let kind: Kind
        public let channelKey: String

        public init(kind: Kind, channelKey: String) {
            self.kind = kind
            self.channelKey = channelKey
        }
    }

    /// Parse the APNs `userInfo`. Every unroutable case (call / badge_update /
    /// unknown type / no chirp_data / no channel / team and world channels /
    /// malformed key) returns nil — the caller then handles it as "present
    /// normally, do not navigate"; better not to jump than to guess.
    public static func route(from userInfo: [AnyHashable: Any]) -> Route? {
        guard let data = userInfo["chirp_data"] as? [String: Any],
            let type = data["type"] as? String
        else { return nil }

        let kind: Kind
        switch type {
        case "message": kind = .message
        case "mention": kind = .mention
        default: return nil  // call / badge_update / silent misc / unknown
        }

        guard let channelId = data["channel_id"] as? String, !channelId.isEmpty
        else { return nil }

        let channelType = data["channel_type"] as? String ?? ""
        let key: String
        switch channelType {
        case "guild":
            key = "g:" + channelId
        case "private":
            key = "p:" + channelId
        case "team", "world":
            // Game-plane channels have no matching session row in the
            // companion, so do not guess a route.
            return nil
        case "":
            // The notification service's own emitters (NotifyNewMessage /
            // NotifyMention) carry no channel_type: DM keys always contain
            // '|' while group ids look like group_<ms>_<n> and never do —
            // route as DM only when '|' is present; stay conservative when
            // unsure.
            guard channelId.contains("|") else { return nil }
            key = "p:" + channelId
        default:
            return nil  // future channel types: do not route until a session surface exists
        }

        // Pass the key shape through the SessionChannel structural gate
        // (reject malformed pairs like 'a|b|c' and empty segments like '|'):
        // a bad key on the navigation stack only opens an empty chat surface,
        // so better not to jump.
        guard SessionChannel(key: key, selfId: "") != nil else { return nil }
        return Route(kind: kind, channelKey: key)
    }
}

/// Foreground presentation verdict (same semantics as the web ChatPage):
/// suppress the banner only when **that conversation is on screen**; present
/// in all other cases — not in a conversation, viewing a different one, or
/// unroutable (nil). Better to over-present than to miss. Background arrivals
/// do not go through here (iOS presents by default).
public enum PushForegroundPolicy {
    public static func shouldPresent(
        activeChannelKey: String?, routeChannelKey: String?
    ) -> Bool {
        guard let active = activeChannelKey, let route = routeChannelKey
        else { return true }
        return active != route
    }
}
