// swift-tools-version: 5.9

import PackageDescription

let package = Package(
    name: "Lib-Speech",
    platforms: [
        .iOS(.v15),
    ],
    products: [
        .library(
            name: "Speech",
            targets: ["Speech"]
        ),
    ],
    targets: [
        .target(name: "Speech"),
    ]
)
