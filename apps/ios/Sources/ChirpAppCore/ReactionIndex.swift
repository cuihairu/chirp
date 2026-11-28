import ChirpProtos
import Foundation

/// Fixed quick-reaction set for phase one (the same eight as the web's
/// QUICK_REACTIONS).
public enum QuickReactions {
    public static let all: [String] = ["👍", "❤️", "😂", "😮", "😢", "😡", "🎉", "👀"]
}

/// Data plane for message reactions (aligned with the web: purely notify-
/// driven — history is not backfilled with reactions;
/// REACTION_ADDED/REMOVED_NOTIFY plus my own add/remove responses maintain
/// it).
public final class ReactionIndex {
    public struct Tally: Equatable {
        public let emoji: String
        public let count: Int
        public let isMine: Bool

        public init(emoji: String, count: Int, isMine: Bool) {
            self.emoji = emoji
            self.count = count
            self.isMine = isMine
        }
    }

    /// One emoji slot; array order = first-arrival order (Swift dictionaries
    /// do not preserve order; the reaction set is capped at eight, so linear
    /// lookup is fine).
    private struct Slot {
        var emoji: String
        var count: Int
        var mine: Bool
    }

    private let lock = NSLock()
    /// messageId → slot array (first-arrival order is the display order).
    private var byMessage: [String: [Slot]] = [:]

    public init() {}

    /// One reaction event (server notify or my own response). count is
    /// clamped to 0 and a zeroed slot is removed.
    public func record(
        messageId: String, emoji: String, userId: String, added: Bool, selfId: String
    ) {
        guard !messageId.isEmpty, !emoji.isEmpty else { return }
        lock.lock()
        defer { lock.unlock() }
        var slots = byMessage[messageId] ?? []
        guard let at = slots.firstIndex(where: { $0.emoji == emoji }) else {
            // remove does not introduce a new slot; add inserts on first
            // arrival.
            if added { slots.append(Slot(emoji: emoji, count: 1, mine: userId == selfId)) }
            if !slots.isEmpty { byMessage[messageId] = slots }
            return
        }
        if added {
            slots[at].count += 1
            if userId == selfId { slots[at].mine = true }
        } else {
            slots[at].count -= 1
            if userId == selfId { slots[at].mine = false }
            if slots[at].count <= 0 { slots.remove(at: at) }
        }
        if slots.isEmpty {
            byMessage.removeValue(forKey: messageId)
        } else {
            byMessage[messageId] = slots
        }
    }

    /// Overwrite that slot with the server's aggregate (the reaction from
    /// ADD_REACTION_RESP is the truth — the server fans notifies out only
    /// to the other channel members, the operator is not in the fan-out,
    /// so my own reaction can only land via the response aggregate; same as
    /// the web's setReaction).
    public func applyAggregate(
        messageId: String, reaction: Chirp_Chat_MessageReaction, selfId: String
    ) {
        guard !messageId.isEmpty, !reaction.emoji.isEmpty, reaction.count > 0 else { return }
        lock.lock()
        defer { lock.unlock() }
        var slots = byMessage[messageId] ?? []
        let slot = Slot(
            emoji: reaction.emoji, count: Int(reaction.count), mine: reaction.reactedByMe)
        if let at = slots.firstIndex(where: { $0.emoji == reaction.emoji }) {
            slots[at] = slot
        } else {
            slots.append(slot)
        }
        byMessage[messageId] = slots
    }

    /// Reaction count for that message (first-arrival order).
    public func tallies(messageId: String) -> [Tally] {
        lock.lock()
        defer { lock.unlock() }
        return (byMessage[messageId] ?? []).map {
            Tally(emoji: $0.emoji, count: $0.count, isMine: $0.mine)
        }
    }

    public func isMine(messageId: String, emoji: String) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return byMessage[messageId]?.first(where: { $0.emoji == emoji })?.mine ?? false
    }
}
