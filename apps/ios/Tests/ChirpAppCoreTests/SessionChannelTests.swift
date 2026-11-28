import ChirpProtos
import XCTest
@testable import ChirpAppCore

/// Navigation-key decoding and channel-type mapping (P4e; the key shape is literally isomorphic with web models.ts).
final class SessionChannelTests: XCTestCase {
    func testDmKeyRoundTripsFromBothSides() {
        let channel = SessionChannel.dm(selfId: "alice", peerId: "bob")
        XCTAssertEqual(channel.key, "p:alice|bob")
        XCTAssertEqual(channel.channelId, "alice|bob")
        XCTAssertEqual(channel.peerId, "bob")
        XCTAssertEqual(channel.channelType, .private)

        // Decoding from both sides yields peer = the other side.
        XCTAssertEqual(SessionChannel(key: "p:alice|bob", selfId: "alice")?.peerId, "bob")
        XCTAssertEqual(SessionChannel(key: "p:alice|bob", selfId: "bob")?.peerId, "alice")
        XCTAssertEqual(SessionChannel(key: "p:alice|bob", selfId: "carol")?.peerId, "alice",
            "旁观者拿先位当对端(伴侣面不会出现,口径钉死)")
    }

    func testGroupKeyRoundTrips() {
        let channel = SessionChannel.group("g1")
        XCTAssertEqual(channel.key, "g:g1")
        XCTAssertEqual(channel.channelId, "g1")
        XCTAssertEqual(channel.peerId, "g1")
        XCTAssertEqual(channel.channelType, .guild)
        XCTAssertEqual(SessionChannel(key: "g:g1", selfId: "alice")?.peerId, "g1")
        XCTAssertEqual(SessionChannel(key: "g:g1", selfId: "alice")?.kind, .group)
    }

    func testMalformedKeysRejected() {
        XCTAssertNil(SessionChannel(key: "alice|bob", selfId: "alice"), "无前缀")
        XCTAssertNil(SessionChannel(key: "team:t1", selfId: "alice"), "未知前缀")
        XCTAssertNil(SessionChannel(key: "g:", selfId: "alice"), "空群 id")
        XCTAssertNil(SessionChannel(key: "p:", selfId: "alice"), "空对")
        XCTAssertNil(SessionChannel(key: "p:a|b|c", selfId: "alice"), "三段不是对")
        XCTAssertNil(SessionChannel(key: "", selfId: "alice"))
    }
}
