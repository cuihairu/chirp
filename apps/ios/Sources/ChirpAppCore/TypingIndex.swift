import ChirpProtos
import Foundation

/// "Typing" data plane (aligned with the web typing_store: client-side TTL
/// of 6s, the server also broadcasts stop; self-reported entries never
/// enter the table).
public final class TypingIndex {
    /// Same value as the web TYPING_TTL_MS.
    public static let ttlMs: Int64 = 6_000

    private let lock = NSLock()
    /// channelKey ("type|id") → userId → time of the most recent report.
    private var lastSeen: [String: [String: Int64]] = [:]

    public init() {}

    public static func channelKey(
        channelType: Chirp_Chat_ChannelType, channelId: String
    ) -> String {
        "\(channelType.rawValue)|\(channelId)"
    }

    public func record(_ indicator: Chirp_Chat_TypingIndicator, selfId: String) {
        guard indicator.userID != selfId, !indicator.userID.isEmpty else { return }
        lock.lock()
        defer { lock.unlock() }
        var channel = lastSeen[Self.channelKey(
            channelType: indicator.channelType, channelId: indicator.channelID)] ?? [:]
        if indicator.isTyping {
            channel[indicator.userID] = indicator.timestamp
        } else {
            channel.removeValue(forKey: indicator.userID)
        }
        lastSeen[Self.channelKey(
            channelType: indicator.channelType, channelId: indicator.channelID)] = channel
    }

    /// Users still typing within the TTL in this channel (self already
    /// excluded; expired entries are lazily cleared).
    public func typists(
        channelType: Chirp_Chat_ChannelType, channelId: String, nowMs: Int64
    ) -> [String] {
        let key = Self.channelKey(channelType: channelType, channelId: channelId)
        lock.lock()
        defer { lock.unlock() }
        var channel = lastSeen[key] ?? [:]
        for (user, at) in channel where nowMs - at >= Self.ttlMs {
            channel.removeValue(forKey: user)
        }
        if channel.isEmpty {
            lastSeen.removeValue(forKey: key)
        } else {
            lastSeen[key] = channel
        }
        return Array(channel.keys)
    }
}
