// swift-tools-version:5.9
// Build with the weld headers and library on the search paths, for example:
//   swift test -Xcc -I<weld>/include -Xlinker -L<folder of libweld>
import PackageDescription

let package = Package(
    name: "Weld",
    products: [.library(name: "Weld", targets: ["Weld"])],
    targets: [
        .systemLibrary(name: "CWeld", path: "Sources/CWeld"),
        .target(name: "Weld", dependencies: ["CWeld"]),
        .testTarget(name: "WeldTests", dependencies: ["Weld"]),
    ]
)
