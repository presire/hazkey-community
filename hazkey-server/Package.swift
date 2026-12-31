// swift-tools-version: 6.1
// swift-tools-versionは、このパッケージのビルドに必要なSwiftの最低バージョンを宣言する

import PackageDescription

let package = Package(
    name: "hazkey-server",
    products: [
        // Productsはパッケージが生成する実行可能ファイルとライブラリを定義し、他のパッケージから利用可能にする
        .executable(
            name: "hazkey-server",
            targets: ["hazkey-server"])
    ],
    traits: [
        "ZenzaiSupport"
    ],
    dependencies: [
        .package(
            url: "https://github.com/presire/AzooKeyKanaKanjiConverter",
            branch: "hazkey-roman-name",
            traits: [.trait(name: "Zenzai", condition: .when(traits: ["ZenzaiSupport"]))]),
        .package(url: "https://github.com/apple/swift-protobuf.git", from: "1.27.0"),
    ],
    targets: [
        .target(name: "CHazkeyLinux"),
        // Targetsは、モジュールまたはテストスイートを定義するパッケージの基本構成要素である
        // Targetsは、このパッケージ内の他のtargetや依存先のproductに依存できる
        .executableTarget(
            name: "hazkey-server",
            dependencies: [
                "CHazkeyLinux",
                .product(
                    name: "KanaKanjiConverterModule",
                    package: "AzooKeyKanaKanjiConverter"),
                .product(
                    name: "SwiftUtils",
                    package: "AzooKeyKanaKanjiConverter"),
                .product(name: "SwiftProtobuf", package: "swift-protobuf"),
            ],
            // constants.swift.inは、CMakeのconfigure_fileテンプレート (生成物: constants.swiftがソース)
            exclude: ["constants.swift.in"],
            swiftSettings: [.interoperabilityMode(.Cxx)],
            linkerSettings: [
                .unsafeFlags(["-Xlinker", "-rpath", "-Xlinker", "$ORIGIN/libllama"])
            ],
        ),
        .testTarget(
            name: "hazkey-server-tests",
            dependencies: [
                "hazkey-server",
                .product(name: "SwiftProtobuf", package: "swift-protobuf"),
            ],
            path: "Tests/hazkey-server",
            swiftSettings: [.interoperabilityMode(.Cxx)],
        ),
    ]
)
