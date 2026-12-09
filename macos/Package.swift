// swift-tools-version:5.9
import PackageDescription

let package = Package(
    name: "NexDisplay",
    platforms: [
        .macOS(.v13)
    ],
    products: [
        .executable(name: "NexDisplay", targets: ["NexDisplay"])
    ],
    targets: [
        .executableTarget(
            name: "NexDisplay",
            path: "Sources/NexDisplay",
            linkerSettings: [
                .linkedFramework("ScreenCaptureKit"),
                .linkedFramework("VideoToolbox"),
                .linkedFramework("CoreMedia"),
                .linkedFramework("CoreVideo"),
                .linkedFramework("ApplicationServices"),
                .linkedFramework("AppKit"),
                .linkedFramework("ImageIO"),
                .linkedFramework("IOKit"),
                .linkedFramework("ServiceManagement")
            ]
        )
    ]
)
