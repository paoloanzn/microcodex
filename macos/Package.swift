// swift-tools-version: 6.0
// SPDX-License-Identifier: Apache-2.0
import PackageDescription

let package = Package(
    name: "MicroCodex",
    platforms: [.macOS(.v15)],
    targets: [
        .executableTarget(name: "MicroCodex"),
        .testTarget(name: "MicroCodexTests", dependencies: ["MicroCodex"]),
    ]
)
