import ChirpProtos
import XCTest
@testable import ChirpAppCore

/// Typing-state data plane (P4a): self excluded, cleared on stop, 6s TTL with lazy expiry (same semantics
/// as web typing_store).
final class TypingIndexTests: XCTestCase {
    private var index: TypingIndex!

    override func setUp() {
        super.setUp()
        index = TypingIndex()
    }

    private func indicator(
        user: String, typing: Bool, at: Int64
    ) -> Chirp_Chat_TypingIndicator {
        var value = Chirp_Chat_TypingIndicator()
        value.channelID = "alice|bob"
        value.channelType = .private
        value.userID = user
        value.username = user
        value.isTyping = typing
        value.timestamp = at
        return value
    }

    func testSelfReportsAreExcluded() {
        index.record(indicator(user: "alice", typing: true, at: 1_000), selfId: "alice")
        XCTAssertTrue(
            index.typists(channelType: .private, channelId: "alice|bob", nowMs: 1_000).isEmpty,
            "自己上报的条目不入表")
    }

    func testStartRecordedStopClears() {
        index.record(indicator(user: "bob", typing: true, at: 1_000), selfId: "alice")
        XCTAssertEqual(
            index.typists(channelType: .private, channelId: "alice|bob", nowMs: 1_000), ["bob"])
        index.record(indicator(user: "bob", typing: false, at: 1_500), selfId: "alice")
        XCTAssertTrue(
            index.typists(channelType: .private, channelId: "alice|bob", nowMs: 1_500).isEmpty)
    }

    func testExpiresAtTtlAndOnlyWithinChannel() {
        index.record(indicator(user: "bob", typing: true, at: 1_000), selfId: "alice")
        // Present within the TTL (1000+5999).
        XCTAssertEqual(
            index.typists(channelType: .private, channelId: "alice|bob", nowMs: 6_999), ["bob"])
        // Expires and is cleared at the 6s mark.
        XCTAssertTrue(
            index.typists(channelType: .private, channelId: "alice|bob", nowMs: 7_000).isEmpty)
        // A different channel under the same key is unaffected (carol reports near the deadline and is still within TTL at 7000).
        var other = Chirp_Chat_TypingIndicator()
        other.channelID = "alice|carol"
        other.channelType = .private
        other.userID = "carol"
        other.isTyping = true
        other.timestamp = 6_500
        index.record(other, selfId: "alice")
        XCTAssertEqual(
            index.typists(channelType: .private, channelId: "alice|carol", nowMs: 7_000),
            ["carol"])
    }

    func testChannelKeyIncludesChannelType() {
        XCTAssertNotEqual(
            TypingIndex.channelKey(channelType: .private, channelId: "x"),
            TypingIndex.channelKey(channelType: .guild, channelId: "x"))
    }
}
