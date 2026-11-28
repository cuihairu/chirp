import Foundation

/// In-group alias snapshot (aligned with the web: groupId → userId → alias;
/// a missing key means unset or cleared). Consumed in two rendering places:
/// member-list rows and group-chat message sender names (ChatMessage has no
/// alias field, so mapping goes through this snapshot rather than changing
/// the protocol). Maintained on two paths — loadGroupMembers rebuilds the
/// whole group from roster rows, and 2124 notifications fold single-point
/// changes (empty string = clear, i.e. remove); no snapshot is stored for
/// groups whose roster has not been loaded.
public final class GroupAliasIndex {
    private let lock = NSLock()
    private var byGroup: [String: [String: String]] = [:]

    public init() {}

    /// Read an in-group alias; unset or a group whose roster is not loaded
    /// returns an empty string (sender-name mapping falls back to the real
    /// name on this).
    public func aliasOf(groupId: String, userId: String) -> String {
        lock.lock()
        defer { lock.unlock() }
        return byGroup[groupId]?[userId] ?? ""
    }

    /// Rebuild the whole group snapshot from the roster (only non-empty
    /// aliases land, same as the loadGroupMembers response rows).
    public func replace(groupId: String, members: [(userId: String, alias: String)]) {
        lock.lock()
        defer { lock.unlock() }
        var aliases: [String: String] = [:]
        for member in members where !member.alias.isEmpty {
            aliases[member.userId] = member.alias
        }
        byGroup[groupId] = aliases
    }

    /// 2124 fold: empty string = clear (removed, sender name falls back to
    /// the real name); ignore when the group's snapshot is not loaded (same
    /// as the web's onGroupMemberAliasUpdated — there is no baseline until
    /// the roster pull).
    public func fold(groupId: String, userId: String, alias: String) {
        lock.lock()
        defer { lock.unlock() }
        guard byGroup[groupId] != nil else { return }
        if alias.isEmpty {
            byGroup[groupId]?.removeValue(forKey: userId)
        } else {
            byGroup[groupId]?[userId] = alias
        }
    }

    /// Clear the snapshot together with the group row on leave/kick (the
    /// iOS service surface clears the same slot, preventing stale mappings
    /// from lingering).
    public func remove(groupId: String) {
        lock.lock()
        defer { lock.unlock() }
        byGroup.removeValue(forKey: groupId)
    }

    public func reset() {
        lock.lock()
        defer { lock.unlock() }
        byGroup = [:]
    }
}
