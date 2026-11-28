import XCTest
@testable import ChirpAppCore

/// From P4e on, addressed by key ('p:' + sorted pair / 'g:' + group id, same slot as the web conversation key).
final class SessionIndexTests: XCTestCase {
    func testDmChannelIdJoinIsOrderIndependent() {
        XCTAssertEqual(SessionIndex.dmChannelId("alice", "bob"), "alice|bob")
        XCTAssertEqual(SessionIndex.dmChannelId("bob", "alice"), "alice|bob")
    }

    func testIncomingAggregatesPerPeerAndCountsUnread() {
        let index = SessionIndex(selfId: "alice")
        index.recordIncoming(dmText("bob", "alice", id: "m1", text: "你好", ts: 100))
        index.recordIncoming(dmText("bob", "alice", id: "m2", text: "在吗", ts: 200))
        index.recordIncoming(dmText("carol", "alice", id: "m3", text: "hi", ts: 150))

        // Inbound DMs fold into the sorted-pair key — the same bucket as outbound 'p:alice|bob'.
        let summaries = index.summaries()
        XCTAssertEqual(summaries.map(\.key), ["p:alice|bob", "p:alice|carol"])  // Timestamps in descending order
        XCTAssertEqual(summaries[0].kind, .dm)
        XCTAssertEqual(summaries[0].peerId, "bob")
        XCTAssertEqual(summaries[0].lastMessage, "在吗")
        XCTAssertEqual(summaries[0].unread, 2)
        XCTAssertEqual(index.unreadTotal(), 3)
    }

    func testOutgoingUpdatesPreviewButNotUnread() {
        let index = SessionIndex(selfId: "alice")
        index.recordIncoming(dmText("bob", "alice", id: "m1", text: "在吗", ts: 100))
        index.recordOutgoing(
            key: "p:alice|bob", peerId: "bob", content: "在的", timestamp: 200)

        let summary = index.summary(key: "p:alice|bob")
        XCTAssertEqual(summary?.lastMessage, "在的")
        XCTAssertEqual(summary?.unread, 1, "发出侧不消耗未读")
    }

    func testMarkReadClearsUnreadOnly() {
        let index = SessionIndex(selfId: "alice")
        index.recordIncoming(dmText("bob", "alice", id: "m1", text: "在吗", ts: 100))
        index.markRead(key: "p:alice|bob")
        XCTAssertEqual(index.summary(key: "p:alice|bob")?.unread, 0)
        XCTAssertEqual(index.summary(key: "p:alice|bob")?.lastMessage, "在吗", "预览保留")
        index.markRead(key: "p:alice|nobody")  // Unknown peer: no side effects
        XCTAssertNil(index.summary(key: "p:alice|nobody"))
    }

    func testEmptySenderDropped() {
        let index = SessionIndex(selfId: "alice")
        index.recordIncoming(dmText("", "alice", id: "m1", text: "?", ts: 100))
        XCTAssertTrue(index.summaries().isEmpty)
    }

    // ---- Group bucket (P4e) ----------------------------------------------------

    /// Group messages go into the 'g:' bucket by channel: different senders in one group land in one row, and **no longer** fold by sender
    /// into a DM session (regression vector: the peer is the group, not the sender).
    func testGroupIncomingBucketsByChannelNotSender() {
        let index = SessionIndex(selfId: "alice")
        index.recordIncoming(groupText("bob", groupId: "g1", id: "m1", text: "早", ts: 100))
        index.recordIncoming(groupText("carol", groupId: "g1", id: "m2", text: "好", ts: 200))

        let summaries = index.summaries()
        XCTAssertEqual(summaries.count, 1, "一个群一行,不按发信人裂行")
        XCTAssertEqual(summaries[0].key, "g:g1")
        XCTAssertEqual(summaries[0].kind, .group)
        XCTAssertEqual(summaries[0].peerId, "g1")
        XCTAssertEqual(summaries[0].lastMessage, "好")
        XCTAssertEqual(summaries[0].unread, 2)
        XCTAssertNil(
            index.summary(key: "p:alice|bob"), "群消息不落发信人的 DM 会话")
        XCTAssertNil(
            index.summary(key: "p:alice|carol"), "群消息不落发信人的 DM 会话")
    }

    func testGroupEmptyChannelDropped() {
        let index = SessionIndex(selfId: "alice")
        index.recordIncoming(groupText("bob", groupId: "", id: "m1", text: "?", ts: 100))
        XCTAssertTrue(index.summaries().isEmpty)
    }

    /// Roster bootstrap: ensureGroup first lands an empty row (no preview), later messages accumulate in that same row;
    /// remove discards the whole row (preview and unread together).
    func testEnsureGroupBootstrapsRowThenRemoveDropsIt() {
        let index = SessionIndex(selfId: "alice")
        index.ensureGroup(groupId: "g1")
        var summary = index.summary(key: "g:g1")
        XCTAssertEqual(summary?.kind, .group)
        XCTAssertEqual(summary?.lastMessage, "")
        XCTAssertEqual(summary?.unread, 0)

        index.recordIncoming(groupText("bob", groupId: "g1", id: "m1", text: "早", ts: 100))
        summary = index.summary(key: "g:g1")
        XCTAssertEqual(summary?.lastMessage, "早")
        XCTAssertEqual(summary?.unread, 1)

        index.ensureGroup(groupId: "g1")  // Idempotent: an existing entry leaves the preview untouched
        XCTAssertEqual(index.summary(key: "g:g1")?.unread, 1)
        index.ensureGroup(groupId: "")  // Empty id has no side effects

        index.remove(key: "g:g1")
        XCTAssertNil(index.summary(key: "g:g1"))
        XCTAssertEqual(index.unreadTotal(), 0)
    }

    // ---- Snapshot persistence (P6) --------------------------------------------

    /// Construction replay: preview/unread/timestamp survive a "restart"; kind/peerId are decoded from the key
    /// (the wire format stores no redundancy).
    func testSnapshotHydratesSummariesOnInit() {
        let mem = MemorySnapshotIO()
        let seed = SessionIndex(selfId: "alice", snapshotIO: mem.io())
        seed.recordIncoming(dmText("bob", "alice", id: "m1", text: "在吗", ts: 200))
        seed.recordOutgoing(
            key: "p:alice|carol", peerId: "carol", content: "hi", timestamp: 300)
        seed.ensureGroup(groupId: "g1")

        let restored = SessionIndex(selfId: "alice", snapshotIO: mem.io())
        let summaries = restored.summaries()
        XCTAssertEqual(
            summaries.map(\.key), ["p:alice|carol", "p:alice|bob", "g:g1"],
            "时间戳降序,无预览的群行垫底")
        XCTAssertEqual(summaries[1].unread, 1, "未读跨启动存活")
        XCTAssertEqual(summaries[1].lastMessage, "在吗")
        XCTAssertEqual(summaries[2].kind, .group)
        XCTAssertEqual(summaries[2].peerId, "g1")
    }

    /// Direct wire-format injection (v1): bad lines are dropped (malformed key/unknown prefix/another user's DM pair), negative unread is clamped to 0
    /// — the key is the identity; loading passes the SessionChannel structural gate plus the membership gate requiring the self side.
    func testSnapshotDropsMalformedForeignRowsAndClampsUnread() {
        let mem = MemorySnapshotIO()
        mem.data = Data("""
            {"v":1,"rows":[
              {"key":"p:a|b|c","lastMessage":"x","lastTimestamp":1,"unread":1},
              {"key":"x:y","lastMessage":"x","lastTimestamp":1,"unread":1},
              {"key":"p:carol|dave","lastMessage":"别家","lastTimestamp":2,"unread":5},
              {"key":"p:alice|bob","lastMessage":"合法","lastTimestamp":3,"unread":-4},
              {"key":"g:g1","lastMessage":"群","lastTimestamp":4,"unread":2}
            ]}
            """.utf8)
        let index = SessionIndex(selfId: "alice", snapshotIO: mem.io())
        XCTAssertEqual(
            index.summaries().map(\.key), ["g:g1", "p:alice|bob"],
            "只剩合法且含自己侧的行")
        XCTAssertEqual(index.summary(key: "p:alice|bob")?.unread, 0, "负未读钳 0")
        XCTAssertEqual(index.summary(key: "g:g1")?.unread, 2)
    }

    /// Foreign versions and corrupt bytes: always treated as a fresh start (previews are a rebuildable cache surface, no error).
    func testSnapshotVersionGateAndCorruptionYieldFreshIndex() {
        let mem = MemorySnapshotIO()
        mem.data = Data("""
            {"v":2,"rows":[{"key":"p:alice|bob","lastMessage":"x","lastTimestamp":1,"unread":1}]}
            """.utf8)
        XCTAssertTrue(
            SessionIndex(selfId: "alice", snapshotIO: mem.io()).summaries().isEmpty,
            "异版本不猜格式")

        mem.data = Data("not json".utf8)
        XCTAssertTrue(
            SessionIndex(selfId: "alice", snapshotIO: mem.io()).summaries().isEmpty,
            "破损字节当全新开始")
    }

    /// markRead/remove changes are also persisted: clearing and row removal both survive a restart.
    func testMarkReadAndRemovePersistAcrossRelaunch() {
        let mem = MemorySnapshotIO()
        let seed = SessionIndex(selfId: "alice", snapshotIO: mem.io())
        seed.recordIncoming(dmText("bob", "alice", id: "m1", text: "在吗", ts: 100))
        seed.markRead(key: "p:alice|bob")

        let restored = SessionIndex(selfId: "alice", snapshotIO: mem.io())
        XCTAssertEqual(restored.summary(key: "p:alice|bob")?.unread, 0, "清零跨启动")
        XCTAssertEqual(
            restored.summary(key: "p:alice|bob")?.lastMessage, "在吗", "预览保留")

        restored.remove(key: "p:alice|bob")
        let afterDelete = SessionIndex(selfId: "alice", snapshotIO: mem.io())
        XCTAssertTrue(afterDelete.summaries().isEmpty, "删除跨启动")
    }

    /// No-ops are not persisted: markRead/remove on unknown keys and ensureGroup on an existing row write nothing.
    func testNoOpMutationsDoNotSave() {
        let mem = MemorySnapshotIO()
        let index = SessionIndex(selfId: "alice", snapshotIO: mem.io())
        XCTAssertEqual(mem.saves, 0, "构造不写(无快照/无变更)")

        index.markRead(key: "p:alice|nobody")
        index.remove(key: "g:ghost")
        XCTAssertEqual(mem.saves, 0, "未知键不动不写")

        index.ensureGroup(groupId: "g1")
        XCTAssertEqual(mem.saves, 1, "新行落一盘")
        index.ensureGroup(groupId: "g1")
        XCTAssertEqual(mem.saves, 1, "幂等不再写")
    }

    /// Roster bootstrap does not overwrite replayed previews (the post-login refreshGroups path).
    func testEnsureGroupKeepsHydratedPreview() {
        let mem = MemorySnapshotIO()
        let seed = SessionIndex(selfId: "alice", snapshotIO: mem.io())
        seed.ensureGroup(groupId: "g1")
        seed.recordIncoming(groupText("bob", groupId: "g1", id: "m1", text: "早", ts: 100))

        let restored = SessionIndex(selfId: "alice", snapshotIO: mem.io())
        restored.ensureGroup(groupId: "g1")
        let summary = restored.summary(key: "g:g1")
        XCTAssertEqual(summary?.lastMessage, "早", "已有行不动预览")
        XCTAssertEqual(summary?.unread, 1)
    }
}
