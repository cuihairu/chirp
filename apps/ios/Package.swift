// swift-tools-version:6.0
// chirp iOS — SwiftPM protocol package. Language mode stays .v5 on purpose:
// the connection is a lock-serialized port (dart's single event loop → one
// recursive lock) and strict concurrency would demand Sendable surgery
// without adding safety the lock doesn't already provide. The committed
// gencode in Sources/ChirpProtos was produced by protoc-gen-swift 1.38.1
// (matching the pinned SwiftProtobuf below).
import PackageDescription

let package = Package(
    name: "chirp-ios",
    // WsTransportDarwin's URLSessionWebSocketTask needs iOS 13/macOS 10.15+.
    // Without this declaration SwiftPM compiles the package against the iOS
    // 12 floor — an Xcode app project (deployment target 17) that references
    // the local package still builds it against the package's own floor, and
    // availability checks fail (observed on the first CI run).
    // The Linux gate is unaffected by platforms.
    platforms: [
        .iOS(.v13),
        .macOS(.v10_15),
    ],
    products: [
        .library(name: "ChirpProtocol", targets: ["ChirpProtocol"]),
        // UI-free app logic (state machine drafts, device identity, host
        // config): lives in the package so `swift test` covers it on both
        // Linux (the local gate) and macOS (the CI leg) — the SwiftUI shell
        // in ChirpCompanion/ stays thin over it.
        .library(name: "ChirpAppCore", targets: ["ChirpAppCore"]),
    ],
    dependencies: [
        .package(url: "https://github.com/apple/swift-protobuf.git", exact: "1.38.1"),
    ],
    targets: [
        .target(
            name: "CChirpGzip",
            linkerSettings: [.linkedLibrary("z")]
        ),
        .target(
            name: "ChirpProtos",
            dependencies: [.product(name: "SwiftProtobuf", package: "swift-protobuf")],
            swiftSettings: [.swiftLanguageMode(.v5)]
        ),
        .target(
            name: "ChirpProtocol",
            dependencies: ["ChirpProtos", "CChirpGzip"],
            swiftSettings: [.swiftLanguageMode(.v5)]
        ),
        .target(
            name: "ChirpAppCore",
            dependencies: ["ChirpProtocol"],
            swiftSettings: [.swiftLanguageMode(.v5)]
        ),
        .testTarget(
            name: "ChirpProtocolTests",
            dependencies: ["ChirpProtocol", "ChirpProtos"],
            swiftSettings: [.swiftLanguageMode(.v5)]
        ),
        .testTarget(
            name: "ChirpAppCoreTests",
            dependencies: [
                "ChirpAppCore",
                // P2 service-level tests drive a fake transport/virtual clock
                // directly (same technique as the protocol package tests).
                "ChirpProtocol",
                "ChirpProtos",
                .product(name: "SwiftProtobuf", package: "swift-protobuf"),
            ],
            swiftSettings: [.swiftLanguageMode(.v5)]
        ),
    ]
)
