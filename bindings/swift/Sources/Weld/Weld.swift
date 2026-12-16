import CWeld
import Foundation

/// Why a call failed, as the C interface's WELD_ERROR_ codes; unknown stands for one a later library adds.
public enum ErrorCode: Int32, Sendable {
    case invalidPatch = 1, unsupported, limits, oldMismatch, newMismatch, io, exists, cancelled, outOfMemory,
        invalidArgument, busy, `internal`
    case unknown = -1
}

public struct WeldError: Error, Sendable {
    public let code: ErrorCode
    /// Bytes of the patch read when the error was found; 0 when the patch is not involved.
    public let offset: UInt64
    public let detail: String
}

/// unknown stands for a phase a later library adds.
public enum Phase: Int32, Sendable {
    case search, encode, check, rebuild, write, scan, stage, commit
    case unknown = -1
}

public struct Progress: Sendable {
    public let phase: Phase
    public let done: UInt64
    public let total: UInt64
}

public enum Profile: Int32, Sendable { case balanced = 0, fast, max }

public enum Codec: Int32, Sendable { case zstd = 1, lzma2, lz4, raw }

/// Stops the calls given it, from any thread. Once requested, it stays requested.
public final class Cancel: @unchecked Sendable {
    let handle: OpaquePointer

    public init() {
        guard let handle = weld_cancel_create() else { fatalError("out of memory") }
        self.handle = handle
    }

    public func request() {
        weld_cancel_request(handle)
    }

    deinit {
        weld_cancel_destroy(handle)
    }
}

/// Called on weld's threads, never twice at once for one call; returning true stops the call.
public typealias ProgressHandler = @Sendable (Progress) -> Bool

public struct DiffOptions: Sendable {
    public var profile: Profile = .balanced
    /// 1 to 22, or 0 for the profile's.
    public var level: Int32 = 0
    /// LZMA2 for the max profile and zstd for the others unless set.
    public var codec: Codec?
    /// 0 uses every core.
    public var threads: Int32 = 0
    public var memoryBudget: UInt64 = 0
    public var executableAware = true
    public var transformStreams = true
    public var progress: ProgressHandler?
    public var cancel: Cancel?

    public init() {}
}

public struct ApplyOptions: Sendable {
    /// 0 uses every core.
    public var threads: Int32 = 0
    /// Heap bytes apply may allocate, or 0 for a safe share of physical memory.
    public var memoryLimit: UInt64 = 0
    public var verifyOld = true
    public var progress: ProgressHandler?
    public var cancel: Cancel?

    public init() {}
}

public struct PatchInfo: Sendable, Equatable {
    public let version: UInt32
    public let oldSize: UInt64
    public let newSize: UInt64
    public let oldHash: [UInt8]
    public let newHash: [UInt8]
    public let hashSize: UInt32
    public let chunks: UInt64
    public let memory: UInt64
    public let executableAware: Bool
    public let executableFormat: Int32
    public let instructionSet: Int32
    public let executableElements: UInt64
    public let mapBlocks: UInt64
    public let changedFields: UInt64
    public let executableRules: UInt64
    public let compressedStreams: UInt64
}

public struct TreeInfo: Sendable, Equatable {
    public let files, folders, links, kept, copied, rebuilt, removed, read: UInt64
    public let patch: PatchInfo
}

private final class ProgressBox {
    let handler: ProgressHandler
    init(_ handler: @escaping ProgressHandler) { self.handler = handler }
}

private let report: weld_progress_fn = { context, progress in
    guard let context, let progress else { return 0 }
    let box = Unmanaged<ProgressBox>.fromOpaque(context).takeUnretainedValue()
    let phase = Phase(rawValue: progress.pointee.phase) ?? .unknown
    return box.handler(Progress(phase: phase, done: progress.pointee.done, total: progress.pointee.total)) ? 1 : 0
}

private func check(_ status: Int32, _ error: inout weld_error) throws {
    guard status != 0 else { return }
    let detail = withUnsafeBytes(of: &error.detail) { raw in
        String(decoding: raw.prefix(while: { $0 != 0 }), as: UTF8.self)
    }
    throw WeldError(code: ErrorCode(rawValue: status) ?? .unknown, offset: error.offset, detail: detail)
}

private func withDiffOptions<T>(_ options: DiffOptions, _ body: (UnsafePointer<weld_diff_options>) throws -> T) rethrows -> T {
    var raw = weld_diff_options()
    raw.size = MemoryLayout<weld_diff_options>.size
    raw.profile = options.profile.rawValue
    raw.level = options.level
    raw.codec = options.codec?.rawValue ?? 0
    raw.threads = options.threads
    raw.memory_budget = options.memoryBudget
    raw.no_executable_aware = options.executableAware ? 0 : 1
    raw.no_transform_streams = options.transformStreams ? 0 : 1
    raw.cancel = options.cancel?.handle
    let box = options.progress.map(ProgressBox.init)
    if let box {
        raw.progress = report
        raw.progress_context = Unmanaged.passUnretained(box).toOpaque()
    }
    return try withExtendedLifetime(box) { try body(&raw) }
}

private func withApplyOptions<T>(_ options: ApplyOptions, _ body: (UnsafePointer<weld_apply_options>) throws -> T) rethrows -> T {
    var raw = weld_apply_options()
    raw.size = MemoryLayout<weld_apply_options>.size
    raw.threads = options.threads
    raw.memory_limit = options.memoryLimit
    raw.no_verify_old = options.verifyOld ? 0 : 1
    raw.cancel = options.cancel?.handle
    let box = options.progress.map(ProgressBox.init)
    if let box {
        raw.progress = report
        raw.progress_context = Unmanaged.passUnretained(box).toOpaque()
    }
    return try withExtendedLifetime(box) { try body(&raw) }
}

private func withPath<T>(_ url: URL?, _ body: (UnsafePointer<CChar>?) throws -> T) rethrows -> T {
    guard let url else { return try body(nil) }
    return try url.path.withCString { try body($0) }
}

private func patchInfo(_ raw: weld_patch_info) -> PatchInfo {
    let oldHash = withUnsafeBytes(of: raw.old_hash) { Array($0) }
    let newHash = withUnsafeBytes(of: raw.new_hash) { Array($0) }
    return PatchInfo(version: raw.version, oldSize: raw.old_size, newSize: raw.new_size, oldHash: oldHash,
                     newHash: newHash, hashSize: raw.hash_size, chunks: raw.chunks, memory: raw.memory,
                     executableAware: raw.executable_aware != 0, executableFormat: raw.executable_format,
                     instructionSet: raw.instruction_set, executableElements: raw.executable_elements,
                     mapBlocks: raw.map_blocks, changedFields: raw.changed_fields,
                     executableRules: raw.executable_rules, compressedStreams: raw.compressed_streams)
}

private func treeInfo(_ raw: weld_tree_info, _ patch: weld_patch_info) -> TreeInfo {
    TreeInfo(files: raw.files, folders: raw.folders, links: raw.links, kept: raw.kept, copied: raw.copied,
             rebuilt: raw.rebuilt, removed: raw.removed, read: raw.read, patch: patchInfo(patch))
}

/// Binary diff and patch through the C interface of the weld shared library. Calls may run on any thread.
public enum Weld {
    public static var version: String { String(cString: weld_version()) }

    /// A patch that turns old into new.
    public static func diff(_ old: Data, _ new: Data, options: DiffOptions = DiffOptions()) throws -> Data {
        var error = weld_error()
        var patch: UnsafeMutablePointer<UInt8>?
        var size = 0
        let status = withDiffOptions(options) { raw in
            old.withUnsafeBytes { o in
                new.withUnsafeBytes { n in
                    weld_diff_buffer(o.bindMemory(to: UInt8.self).baseAddress, o.count,
                                     n.bindMemory(to: UInt8.self).baseAddress, n.count, &patch, &size, raw, &error)
                }
            }
        }
        defer { weld_free(patch) }
        try check(status, &error)
        return patch.map { Data(bytes: $0, count: size) } ?? Data()
    }

    public static func inspect(_ patch: Data) throws -> PatchInfo {
        var info = weld_patch_info()
        info.size = MemoryLayout<weld_patch_info>.size
        var error = weld_error()
        let status = patch.withUnsafeBytes { p in
            weld_inspect(p.bindMemory(to: UInt8.self).baseAddress, p.count, &info, &error)
        }
        try check(status, &error)
        return patchInfo(info)
    }

    /// Checks what of the patch does not need the old file.
    public static func verify(_ patch: Data) throws -> PatchInfo {
        var info = weld_patch_info()
        info.size = MemoryLayout<weld_patch_info>.size
        var error = weld_error()
        let status = patch.withUnsafeBytes { p in
            weld_verify(p.bindMemory(to: UInt8.self).baseAddress, p.count, nil, &info, &error)
        }
        try check(status, &error)
        return patchInfo(info)
    }

    /// The new file that the patch makes from old.
    public static func apply(_ old: Data, _ patch: Data, options: ApplyOptions = ApplyOptions()) throws -> Data {
        var size: UInt64 = 0
        var error = weld_error()
        let sized = withApplyOptions(options) { raw in
            patch.withUnsafeBytes { p in
                weld_apply_size(p.bindMemory(to: UInt8.self).baseAddress, p.count, raw, &size, &error)
            }
        }
        try check(sized, &error)
        guard let count = Int(exactly: size) else {
            throw WeldError(code: .limits, offset: 0, detail: "the new file does not fit in memory")
        }
        var out = Data(count: count)
        let status = withApplyOptions(options) { raw in
            old.withUnsafeBytes { o in
                patch.withUnsafeBytes { p in
                    out.withUnsafeMutableBytes { b in
                        weld_apply(o.bindMemory(to: UInt8.self).baseAddress, o.count,
                                   p.bindMemory(to: UInt8.self).baseAddress, p.count,
                                   b.bindMemory(to: UInt8.self).baseAddress, b.count, raw, &error)
                    }
                }
            }
        }
        try check(status, &error)
        return out
    }

    /// diff on another thread; cancelling the task stops it.
    public static func diffAsync(_ old: Data, _ new: Data, options: DiffOptions = DiffOptions()) async throws -> Data {
        var options = options
        let cancel = options.cancel ?? Cancel()
        options.cancel = cancel
        let given = options
        return try await withTaskCancellationHandler {
            try await Task.detached { try Weld.diff(old, new, options: given) }.value
        } onCancel: {
            cancel.request()
        }
    }

    public static func diffFile(_ old: URL, _ new: URL, _ patch: URL, overwrite: Bool = false,
                                options: DiffOptions = DiffOptions()) throws {
        var files = weld_file_options()
        files.size = MemoryLayout<weld_file_options>.size
        files.overwrite = overwrite ? 1 : 0
        var error = weld_error()
        let status = withDiffOptions(options) { raw in
            weld_diff_file(old.path, new.path, patch.path, raw, &files, &error)
        }
        try check(status, &error)
    }

    public static func applyFile(_ old: URL, _ patch: URL, _ new: URL, overwrite: Bool = false,
                                 options: ApplyOptions = ApplyOptions()) throws {
        var files = weld_file_options()
        files.size = MemoryLayout<weld_file_options>.size
        files.overwrite = overwrite ? 1 : 0
        var error = weld_error()
        let status = withApplyOptions(options) { raw in
            weld_apply_file(old.path, patch.path, new.path, raw, &files, &error)
        }
        try check(status, &error)
    }

    /// Rebuilds the new file over file, journaled so that a call after a crash goes on.
    public static func applyInPlace(_ file: URL, _ patch: URL, options: ApplyOptions = ApplyOptions()) throws {
        var error = weld_error()
        let status = withApplyOptions(options) { raw in weld_apply_in_place(file.path, patch.path, raw, nil, &error) }
        try check(status, &error)
    }

    public static func inspectFile(_ patch: URL) throws -> PatchInfo {
        var info = weld_patch_info()
        info.size = MemoryLayout<weld_patch_info>.size
        var error = weld_error()
        try check(weld_inspect_file(patch.path, &info, &error), &error)
        return patchInfo(info)
    }

    /// With an old file, also rebuilds the new file without keeping it.
    public static func verifyFile(_ patch: URL, old: URL? = nil) throws -> PatchInfo {
        var info = weld_patch_info()
        info.size = MemoryLayout<weld_patch_info>.size
        var error = weld_error()
        let status = withPath(old) { weld_verify_file(patch.path, $0, nil, &info, &error) }
        try check(status, &error)
        return patchInfo(info)
    }

    public static func diffTree(_ old: URL, _ new: URL, _ patch: URL, overwrite: Bool = false,
                                options: DiffOptions = DiffOptions()) throws {
        var trees = weld_tree_options()
        trees.size = MemoryLayout<weld_tree_options>.size
        trees.overwrite = overwrite ? 1 : 0
        var error = weld_error()
        let status = withDiffOptions(options) { raw in
            weld_diff_tree(old.path, new.path, patch.path, raw, &trees, &error)
        }
        try check(status, &error)
    }

    public static func applyTree(_ tree: URL, _ patch: URL, backup: Bool = false,
                                 options: ApplyOptions = ApplyOptions()) throws {
        var trees = weld_tree_options()
        trees.size = MemoryLayout<weld_tree_options>.size
        trees.backup = backup ? 1 : 0
        var error = weld_error()
        let status = withApplyOptions(options) { raw in weld_apply_tree(tree.path, patch.path, raw, &trees, &error) }
        try check(status, &error)
    }

    public static func rollbackTree(_ tree: URL) throws {
        var error = weld_error()
        try check(weld_rollback_tree(tree.path, nil, &error), &error)
    }

    public static func inspectTree(_ patch: URL) throws -> TreeInfo {
        var info = weld_tree_info()
        info.size = MemoryLayout<weld_tree_info>.size
        var inner = weld_patch_info()
        inner.size = MemoryLayout<weld_patch_info>.size
        var error = weld_error()
        try check(weld_inspect_tree(patch.path, &info, &inner, &error), &error)
        return treeInfo(info, inner)
    }

    /// With an old tree, also rebuilds what applyTree would without writing it.
    public static func verifyTree(_ patch: URL, old: URL? = nil) throws -> TreeInfo {
        var info = weld_tree_info()
        info.size = MemoryLayout<weld_tree_info>.size
        var inner = weld_patch_info()
        inner.size = MemoryLayout<weld_patch_info>.size
        var error = weld_error()
        let status = withPath(old) { weld_verify_tree(patch.path, $0, nil, &info, &inner, &error) }
        try check(status, &error)
        return treeInfo(info, inner)
    }
}
