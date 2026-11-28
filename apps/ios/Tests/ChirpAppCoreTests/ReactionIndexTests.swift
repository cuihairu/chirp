import ChirpProtos
import XCTest
@testable import ChirpAppCore

/// Quick-reaction data plane (P4a): incremental event accounting, aggregation override, clear-to-delete slot, owner semantics.
final class ReactionIndexTests: XCTestCase {
    private var index: ReactionIndex!

    override func setUp() {
        super.setUp()
        index = ReactionIndex()
    }

    func testAddRecordsCountAndMine() {
        index.record(messageId: "m1", emoji: "👍", userId: "alice", added: true, selfId: "alice")
        index.record(messageId: "m1", emoji: "👍", userId: "bob", added: true, selfId: "alice")
        let tallies = index.tallies(messageId: "m1")
        XCTAssertEqual(tallies.count, 1)
        XCTAssertEqual(tallies[0].emoji, "👍")
        XCTAssertEqual(tallies[0].count, 2)
        XCTAssertTrue(tallies[0].isMine)
        XCTAssertTrue(index.isMine(messageId: "m1", emoji: "👍"))
    }

    func testRemoveDecrementsAndDropsEmptySlot() {
        index.record(messageId: "m1", emoji: "👍", userId: "bob", added: true, selfId: "alice")
        index.record(messageId: "m1", emoji: "👍", userId: "bob", added: false, selfId: "alice")
        XCTAssertTrue(index.tallies(messageId: "m1").isEmpty, "清零即删槽")
        XCTAssertFalse(index.isMine(messageId: "m1", emoji: "👍"))
    }

    func testRemoveClampsAtZeroAndSkipsEmptyKeys() {
        // Removing an unknown message/slot produces no negative count and introduces no new slot.
        index.record(messageId: "m1", emoji: "👍", userId: "bob", added: false, selfId: "alice")
        XCTAssertTrue(index.tallies(messageId: "m1").isEmpty)
        // Events with an empty id / empty emoji are dropped outright.
        index.record(messageId: "", emoji: "👍", userId: "bob", added: true, selfId: "alice")
        index.record(messageId: "m1", emoji: "", userId: "bob", added: true, selfId: "alice")
        XCTAssertTrue(index.tallies(messageId: "m1").isEmpty)
    }

    func testApplyAggregateOverridesSlot() {
        // Another user's event arrives first, then the server aggregate overrides it (ADD_REACTION_RESP is authoritative).
        index.record(messageId: "m1", emoji: "👍", userId: "bob", added: true, selfId: "alice")
        var reaction = Chirp_Chat_MessageReaction()
        reaction.messageID = "m1"
        reaction.emoji = "👍"
        reaction.count = 5
        reaction.userIds = ["alice", "bob", "carol", "dave", "erin"]
        reaction.reactedByMe = true
        index.applyAggregate(messageId: "m1", reaction: reaction, selfId: "alice")
        let tallies = index.tallies(messageId: "m1")
        XCTAssertEqual(tallies.count, 1)
        XCTAssertEqual(tallies[0].count, 5, "聚合覆盖而非增量叠加")
        XCTAssertTrue(tallies[0].isMine)
        // An aggregate with count=0 / empty emoji does not land (clear semantics match the event stream).
        var zero = Chirp_Chat_MessageReaction()
        zero.emoji = "👍"
        zero.count = 0
        index.applyAggregate(messageId: "m1", reaction: zero, selfId: "alice")
        XCTAssertEqual(index.tallies(messageId: "m1")[0].count, 5)
    }

    func testMultipleEmojisKeepInsertionOrder() {
        index.record(messageId: "m1", emoji: "🎉", userId: "bob", added: true, selfId: "alice")
        index.record(messageId: "m1", emoji: "👍", userId: "bob", added: true, selfId: "alice")
        let tallies = index.tallies(messageId: "m1")
        XCTAssertEqual(tallies.map(\.emoji), ["🎉", "👍"], "展示序=首次到达序")
    }
}
