import Foundation
import Weld
import XCTest

final class WeldTests: XCTestCase {
    static func sample(_ size: Int, _ seed: UInt32) -> Data {
        var state = seed
        return Data((0..<size).map { _ -> UInt8 in
            state = state &* 1_103_515_245 &+ 12_345
            return UInt8((state >> 16) % 64)
        })
    }

    static func edited(_ data: Data, _ seed: UInt32) -> Data {
        var out = [UInt8](data)
        var state = seed
        for _ in 0..<20 {
            state = state &* 1_103_515_245 &+ 12_345
            let at = Int(state >> 4) % out.count
            out.replaceSubrange(at...at, with: [UInt8](repeating: UInt8(truncatingIfNeeded: state >> 8),
                                                       count: 1 + Int(state % 30)))
        }
        return Data(out)
    }

    let old = WeldTests.sample(400_000, 1)
    lazy var new = WeldTests.edited(old, 2)

    func code(_ body: () throws -> Void) -> ErrorCode? {
        do {
            try body()
        } catch let error as WeldError {
            return error.code
        } catch {
            return nil
        }
        return nil
    }

    func testRoundTrip() throws {
        let patch = try Weld.diff(old, new)
        XCTAssertLessThan(patch.count, new.count / 10)
        XCTAssertEqual(try Weld.apply(old, patch), new)
        let info = try Weld.inspect(patch)
        XCTAssertEqual(info.oldSize, UInt64(old.count))
        XCTAssertEqual(info.newSize, UInt64(new.count))
        XCTAssertEqual(try Weld.verify(patch).newSize, UInt64(new.count))
        var single = DiffOptions()
        single.threads = 1
        XCTAssertEqual(try Weld.diff(old, new, options: single), patch)
        XCTAssertFalse(Weld.version.isEmpty)
    }

    func testErrors() throws {
        XCTAssertEqual(code { _ = try Weld.inspect(Data("not a patch at all".utf8)) }, .invalidPatch)
        let patch = try Weld.diff(old, new)
        var wrong = old
        wrong[17] ^= 1
        XCTAssertEqual(code { _ = try Weld.apply(wrong, patch) }, .oldMismatch)
        var limited = ApplyOptions()
        limited.memoryLimit = try Weld.inspect(patch).newSize - 1
        XCTAssertEqual(code { _ = try Weld.apply(old, patch, options: limited) }, .limits)
    }

    func testProgressAndCancel() async throws {
        final class Seen: @unchecked Sendable { var phases: [Phase] = [] }
        let seen = Seen()
        var watched = DiffOptions()
        watched.progress = { progress in
            seen.phases.append(progress.phase)
            return false
        }
        _ = try Weld.diff(old, new, options: watched)
        XCTAssertEqual(seen.phases.first, .search)
        XCTAssertEqual(seen.phases.last, .check)
        var stopping = DiffOptions()
        stopping.progress = { _ in true }
        XCTAssertEqual(code { _ = try Weld.diff(old, new, options: stopping) }, .cancelled)

        let cancel = Cancel()
        cancel.request()
        var cancelled = DiffOptions()
        cancelled.cancel = cancel
        do {
            _ = try await Weld.diffAsync(old, new, options: cancelled)
            XCTFail("the diff went on")
        } catch let error as WeldError {
            XCTAssertEqual(error.code, .cancelled)
        }
    }

    func testFilesAndTrees() throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("weld-swift-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: root) }
        let at = { (parts: [String]) in parts.reduce(root) { $0.appendingPathComponent($1) } }
        func write(_ url: URL, _ data: Data) throws {
            try FileManager.default.createDirectory(at: url.deletingLastPathComponent(),
                                                    withIntermediateDirectories: true)
            try data.write(to: url)
        }
        let oldFile = WeldTests.sample(100_000, 3)
        let newFile = WeldTests.edited(oldFile, 4)
        try write(at(["old"]), oldFile)
        try write(at(["new"]), newFile)
        try Weld.diffFile(at(["old"]), at(["new"]), at(["patch"]))
        XCTAssertEqual(code { try Weld.diffFile(at(["old"]), at(["new"]), at(["patch"])) }, .exists)
        XCTAssertEqual(try Weld.inspectFile(at(["patch"])).newSize, UInt64(newFile.count))
        _ = try Weld.verifyFile(at(["patch"]), old: at(["old"]))
        try Weld.applyFile(at(["old"]), at(["patch"]), at(["rebuilt"]))
        XCTAssertEqual(try Data(contentsOf: at(["rebuilt"])), newFile)
        try Weld.applyInPlace(at(["old"]), at(["patch"]))
        XCTAssertEqual(try Data(contentsOf: at(["old"])), newFile)

        let a = WeldTests.sample(50_000, 5)
        let b = WeldTests.sample(30_000, 6)
        for tree in ["old-tree", "work"] {
            try write(at([tree, "a.bin"]), a)
            try write(at([tree, "sub", "b.bin"]), b)
        }
        try write(at(["new-tree", "a.bin"]), WeldTests.edited(a, 7))
        try write(at(["new-tree", "moved", "b.bin"]), b)
        try Weld.diffTree(at(["old-tree"]), at(["new-tree"]), at(["tree.weld"]))
        let info = try Weld.inspectTree(at(["tree.weld"]))
        XCTAssertEqual(info.files, 2)
        XCTAssertEqual(info.copied, 1)
        _ = try Weld.verifyTree(at(["tree.weld"]), old: at(["work"]))
        try Weld.applyTree(at(["work"]), at(["tree.weld"]), backup: true)
        XCTAssertEqual(try Data(contentsOf: at(["work", "moved", "b.bin"])), b)
        try Weld.rollbackTree(at(["work"]))
        XCTAssertEqual(try Data(contentsOf: at(["work", "sub", "b.bin"])), b)
    }
}
