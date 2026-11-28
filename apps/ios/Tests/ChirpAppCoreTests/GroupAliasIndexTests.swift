import XCTest
@testable import ChirpAppCore

/// Group-nickname snapshot data plane: whole-group rebuild from the roster / single-point fold from 2124 / cleanup with group rows.
final class GroupAliasIndexTests: XCTestCase {
    func testAliasOfDefaultsToEmptyWhenUnknown() {
        let index = GroupAliasIndex()
        XCTAssertEqual(index.aliasOf(groupId: "g1", userId: "bob"), "")
    }

    func testReplaceRebuildsGroupSkippingEmptyAliases() {
        let index = GroupAliasIndex()
        index.replace(groupId: "g1", members: [
            ("alice", "群主大大"),
            ("bob", ""),        // Empty alias = not set, no snapshot entry
            ("carol", "小卡"),
        ])
        XCTAssertEqual(index.aliasOf(groupId: "g1", userId: "alice"), "群主大大")
        XCTAssertEqual(index.aliasOf(groupId: "g1", userId: "bob"), "")
        XCTAssertEqual(index.aliasOf(groupId: "g1", userId: "carol"), "小卡")

        // Rebuild is roster-authoritative: an alias present last round but absent this round is treated as cleared.
        index.replace(groupId: "g1", members: [("alice", "")])
        XCTAssertEqual(index.aliasOf(groupId: "g1", userId: "alice"), "")
    }

    func testFoldSetsClearsAndIgnoresUnknownGroup() {
        let index = GroupAliasIndex()
        // Groups with no loaded roster get no snapshot entry: an early 2124 is simply ignored (same as web).
        index.fold(groupId: "g9", userId: "bob", alias: "九爷")
        XCTAssertEqual(index.aliasOf(groupId: "g9", userId: "bob"), "")

        index.replace(groupId: "g1", members: [("bob", "老包")])
        index.fold(groupId: "g1", userId: "bob", alias: "包大人")
        XCTAssertEqual(index.aliasOf(groupId: "g1", userId: "bob"), "包大人")
        // Empty string = clear: remove from the snapshot, fall back to the real name.
        index.fold(groupId: "g1", userId: "bob", alias: "")
        XCTAssertEqual(index.aliasOf(groupId: "g1", userId: "bob"), "")
    }

    func testRemoveAndResetClearSnapshots() {
        let index = GroupAliasIndex()
        index.replace(groupId: "g1", members: [("bob", "老包")])
        index.replace(groupId: "g2", members: [("carol", "小卡")])
        index.remove(groupId: "g1")
        XCTAssertEqual(index.aliasOf(groupId: "g1", userId: "bob"), "")
        XCTAssertEqual(index.aliasOf(groupId: "g2", userId: "carol"), "小卡")
        index.reset()
        XCTAssertEqual(index.aliasOf(groupId: "g2", userId: "carol"), "")
    }
}
