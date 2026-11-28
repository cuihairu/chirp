import ChirpProtos
import Foundation

/// Conversation channel reference (P4e; counterpart of the web conversation
/// key): DM and group share one key namespace — navigation values,
/// conversation rows, unread, and history are all addressed by key. The key
/// shape is isomorphic word-for-word with the web models.ts: 'p:' + sorted
/// pair 'a|b' (DM), 'g:' + group id (group).
public struct SessionChannel: Equatable {
    public enum Kind: Equatable {
        case dm
        case group
    }

    /// Server channel id: DM = sorted pair 'a|b', group = group id.
    public let channelId: String
    /// Peer user id (DM) / group id (group) — synonymous with the web
    /// Conversation.peerId.
    public let peerId: String
    public let kind: Kind

    /// Key used for navigation and bookkeeping ('p:a|b' / 'g:gid').
    public var key: String {
        switch kind {
        case .dm: return "p:" + channelId
        case .group: return "g:" + channelId
        }
    }

    /// Wire-surface channel type: group chats go out as GUILD (same as the
    /// web channelTypeOf).
    public var channelType: Chirp_Chat_ChannelType {
        switch kind {
        case .dm: return .private
        case .group: return .guild
        }
    }

    /// DM reference: channel id assembled the same way as the pipeline
    /// (sorted pair, both sides land in the same bucket).
    public static func dm(selfId: String, peerId: String) -> SessionChannel {
        SessionChannel(
            kind: .dm, channelId: SessionIndex.dmChannelId(selfId, peerId), peerId: peerId)
    }

    public static func group(_ groupId: String) -> SessionChannel {
        SessionChannel(kind: .group, channelId: groupId, peerId: groupId)
    }

    /// Decode back from a navigation key. A 'p:' peer = the side that is not
    /// me (when both sides share the id, take the latter); structurally wrong
    /// keys return nil (logout race / bad key, the shell refuses to open on
    /// this).
    public init?(key: String, selfId: String) {
        if key.hasPrefix("p:") {
            let pair = String(key.dropFirst(2)).split(separator: "|", omittingEmptySubsequences: false)
            guard pair.count == 2, !pair[0].isEmpty || !pair[1].isEmpty else { return nil }
            let a = String(pair[0])
            let b = String(pair[1])
            self.kind = .dm
            self.channelId = "\(a)|\(b)"
            self.peerId = a == selfId ? b : a
        } else if key.hasPrefix("g:") {
            let gid = String(key.dropFirst(2))
            guard !gid.isEmpty else { return nil }
            self.kind = .group
            self.channelId = gid
            self.peerId = gid
        } else {
            return nil
        }
    }

    private init(kind: Kind, channelId: String, peerId: String) {
        self.kind = kind
        self.channelId = channelId
        self.peerId = peerId
    }
}
