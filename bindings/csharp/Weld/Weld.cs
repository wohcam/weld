using System;
using System.Runtime.InteropServices;
using System.Threading;

namespace Weld;

public enum ErrorCode
{
    InvalidPatch = 1,
    Unsupported = 2,
    Limits = 3,
    OldMismatch = 4,
    NewMismatch = 5,
    Io = 6,
    Exists = 7,
    Cancelled = 8,
    OutOfMemory = 9,
    InvalidArgument = 10,
    Busy = 11,
    Internal = 12,
}

public enum Phase
{
    Search,
    Encode,
    Check,
    Rebuild,
    Write,
    Scan,
    Stage,
    Commit,
}

public enum Profile
{
    Balanced = 0,
    Fast = 1,
    Max = 2,
}

public enum Codec
{
    Zstd = 1,
    Lzma2 = 2,
    Lz4 = 3,
    Raw = 4,
}

public readonly record struct Progress(Phase Phase, ulong Done, ulong Total);

public sealed class WeldException : Exception
{
    public WeldException(ErrorCode code, ulong offset, string detail)
        : base($"{code}: {detail}")
    {
        Code = code;
        Offset = offset;
        Detail = detail;
    }

    public ErrorCode Code { get; }

    /// <summary>Bytes of the patch read when the error was found; 0 when the patch is not involved.</summary>
    public ulong Offset { get; }

    public string Detail { get; }
}

public sealed record PatchInfo(uint Version, ulong OldSize, ulong NewSize, byte[] OldHash, byte[] NewHash,
    uint HashSize, ulong Chunks, ulong Memory, bool ExecutableAware, int ExecutableFormat, int InstructionSet,
    ulong ExecutableElements, ulong MapBlocks, ulong ChangedFields, ulong ExecutableRules, ulong CompressedStreams);

public sealed record TreeInfo(ulong Files, ulong Folders, ulong Links, ulong Kept, ulong Copied, ulong Rebuilt,
    ulong Removed, ulong Read, PatchInfo Patch);

public sealed class DiffOptions
{
    public Profile Profile { get; init; } = Profile.Balanced;

    /// <summary>1 to 22, or 0 for the profile's.</summary>
    public int Level { get; init; }

    /// <summary>LZMA2 for <see cref="Profile.Max"/> and zstd for the others unless set.</summary>
    public Codec? Codec { get; init; }

    /// <summary>0 uses every core.</summary>
    public int Threads { get; init; }

    public ulong MemoryBudget { get; init; }

    public bool ExecutableAware { get; init; } = true;

    public bool TransformStreams { get; init; } = true;

    /// <summary>Called on weld's threads, never twice at once for one call.</summary>
    public Action<Progress>? Progress { get; init; }
}

public sealed class ApplyOptions
{
    /// <summary>0 uses every core.</summary>
    public int Threads { get; init; }

    /// <summary>Heap bytes apply may allocate, or 0 for a safe share of physical memory.</summary>
    public ulong MemoryLimit { get; init; }

    public bool VerifyOld { get; init; } = true;

    /// <summary>Called on weld's threads, never twice at once for one call.</summary>
    public Action<Progress>? Progress { get; init; }
}

/// <summary>What a call's options point to while it runs: its progress callback and its cancellation.</summary>
internal sealed unsafe class Call : IDisposable
{
    private readonly Action<Progress>? progress;
    private readonly CancellationTokenRegistration registration;
    private GCHandle self;
    private Exception? raised;

    internal Call(Action<Progress>? progress, CancellationToken token)
    {
        this.progress = progress;
        if (progress != null)
        {
            self = GCHandle.Alloc(this);
        }
        if (token.CanBeCanceled)
        {
            Cancel = Native.CancelCreate();
            if (Cancel == IntPtr.Zero)
            {
                throw new OutOfMemoryException();
            }
            IntPtr handle = Cancel;
            registration = token.Register(() => Native.CancelRequest(handle));
        }
    }

    internal IntPtr Cancel { get; }

    internal void Fill(ref Native.DiffOptions options)
    {
        if (progress != null)
        {
            options.Progress = &Report;
            options.ProgressContext = GCHandle.ToIntPtr(self);
        }
        options.Cancel = Cancel;
    }

    internal void Fill(ref Native.ApplyOptions options)
    {
        if (progress != null)
        {
            options.Progress = &Report;
            options.ProgressContext = GCHandle.ToIntPtr(self);
        }
        options.Cancel = Cancel;
    }

    [UnmanagedCallersOnly]
    private static int Report(IntPtr context, Native.ProgressReport* report)
    {
        var call = (Call)GCHandle.FromIntPtr(context).Target!;
        try
        {
            call.progress!(new Progress((Phase)report->Phase, report->Done, report->Total));
            return 0;
        }
        catch (Exception error)
        {
            call.raised = error;
            return 1;
        }
    }

    internal void Check(int status, Native.Error error)
    {
        if (raised != null)
        {
            throw new AggregateException("the progress callback failed", raised);
        }
        Delta.Check(status, error);
    }

    public void Dispose()
    {
        registration.Dispose();
        if (Cancel != IntPtr.Zero)
        {
            Native.CancelDestroy(Cancel);
        }
        if (self.IsAllocated)
        {
            self.Free();
        }
    }
}

/// <summary>Binary diff and patch through the C interface of the weld shared library. Calls may run on any thread.</summary>
public static unsafe class Delta
{
    public static string Version => Marshal.PtrToStringUTF8((IntPtr)Native.Version()) ?? "";

    internal static void Check(int status, Native.Error error)
    {
        if (status == 0)
        {
            return;
        }
        string text = Marshal.PtrToStringUTF8((IntPtr)error.Detail) ?? "";
        throw new WeldException((ErrorCode)status, error.Offset, text);
    }

    private static Native.DiffOptions MakeDiffOptions(DiffOptions? given, Call call)
    {
        given ??= new DiffOptions();
        Native.DiffOptions options = default;
        options.Size = (nuint)sizeof(Native.DiffOptions);
        options.Profile = (int)given.Profile;
        options.Level = given.Level;
        options.Codec = given.Codec is Codec codec ? (int)codec : 0;
        options.Threads = given.Threads;
        options.MemoryBudget = given.MemoryBudget;
        options.NoExecutableAware = given.ExecutableAware ? 0 : 1;
        options.NoTransformStreams = given.TransformStreams ? 0 : 1;
        call.Fill(ref options);
        return options;
    }

    private static Native.ApplyOptions MakeApplyOptions(ApplyOptions? given, Call call)
    {
        given ??= new ApplyOptions();
        Native.ApplyOptions options = default;
        options.Size = (nuint)sizeof(Native.ApplyOptions);
        options.Threads = given.Threads;
        options.MemoryLimit = given.MemoryLimit;
        options.NoVerifyOld = given.VerifyOld ? 0 : 1;
        call.Fill(ref options);
        return options;
    }

    private static PatchInfo ToInfo(Native.PatchInfo raw) => new(raw.Version, raw.OldSize, raw.NewSize,
        new ReadOnlySpan<byte>(raw.OldHash, 32).ToArray(), new ReadOnlySpan<byte>(raw.NewHash, 32).ToArray(),
        raw.HashSize, raw.Chunks, raw.Memory, raw.ExecutableAware != 0, raw.ExecutableFormat, raw.InstructionSet,
        raw.ExecutableElements, raw.MapBlocks, raw.ChangedFields, raw.ExecutableRules, raw.CompressedStreams);

    private static TreeInfo ToTreeInfo(Native.TreeInfo raw, Native.PatchInfo patch) => new(raw.Files, raw.Folders,
        raw.Links, raw.Kept, raw.Copied, raw.Rebuilt, raw.Removed, raw.Read, ToInfo(patch));

    /// <summary>A patch that turns oldData into newData.</summary>
    public static byte[] Diff(ReadOnlySpan<byte> oldData, ReadOnlySpan<byte> newData, DiffOptions? options = null,
        CancellationToken cancellation = default)
    {
        using var call = new Call(options?.Progress, cancellation);
        Native.DiffOptions raw = MakeDiffOptions(options, call);
        Native.Error error;
        IntPtr patch = IntPtr.Zero;
        nuint size = 0;
        int status;
        fixed (byte* oldBytes = oldData, newBytes = newData)
        {
            status = Native.DiffBuffer(oldBytes, (nuint)oldData.Length, newBytes, (nuint)newData.Length, &patch, &size,
                &raw, &error);
        }
        try
        {
            call.Check(status, error);
            return new ReadOnlySpan<byte>((void*)patch, checked((int)size)).ToArray();
        }
        finally
        {
            Native.Free(patch);
        }
    }

    public static PatchInfo Inspect(ReadOnlySpan<byte> patch)
    {
        Native.PatchInfo info = default;
        info.Size = (nuint)sizeof(Native.PatchInfo);
        Native.Error error;
        int status;
        fixed (byte* bytes = patch)
        {
            status = Native.Inspect(bytes, (nuint)patch.Length, &info, &error);
        }
        Check(status, error);
        return ToInfo(info);
    }

    /// <summary>Checks what of the patch does not need the old file.</summary>
    public static PatchInfo Verify(ReadOnlySpan<byte> patch)
    {
        using var call = new Call(null, default);
        Native.ApplyOptions raw = MakeApplyOptions(null, call);
        Native.PatchInfo info = default;
        info.Size = (nuint)sizeof(Native.PatchInfo);
        Native.Error error;
        int status;
        fixed (byte* bytes = patch)
        {
            status = Native.Verify(bytes, (nuint)patch.Length, &raw, &info, &error);
        }
        call.Check(status, error);
        return ToInfo(info);
    }

    /// <summary>Rebuilds the new file into output, which must hold exactly its size.</summary>
    public static void ApplyInto(ReadOnlySpan<byte> oldData, ReadOnlySpan<byte> patch, Span<byte> output,
        ApplyOptions? options = null, CancellationToken cancellation = default)
    {
        using var call = new Call(options?.Progress, cancellation);
        Native.ApplyOptions raw = MakeApplyOptions(options, call);
        Native.Error error;
        int status;
        fixed (byte* oldBytes = oldData, patchBytes = patch, outBytes = output)
        {
            status = Native.Apply(oldBytes, (nuint)oldData.Length, patchBytes, (nuint)patch.Length, outBytes,
                (nuint)output.Length, &raw, &error);
        }
        call.Check(status, error);
    }

    /// <summary>The new file that the patch makes from oldData.</summary>
    public static byte[] Apply(ReadOnlySpan<byte> oldData, ReadOnlySpan<byte> patch, ApplyOptions? options = null,
        CancellationToken cancellation = default)
    {
        ulong size = 0;
        using (var call = new Call(null, default))
        {
            Native.ApplyOptions raw = MakeApplyOptions(options, call);
            Native.Error error;
            int status;
            fixed (byte* bytes = patch)
            {
                status = Native.ApplySize(bytes, (nuint)patch.Length, &raw, &size, &error);
            }
            call.Check(status, error);
        }
        var output = new byte[checked((int)size)];
        ApplyInto(oldData, patch, output, options, cancellation);
        return output;
    }

    private static Native.FileOptions MakeFileOptions(bool overwrite)
    {
        Native.FileOptions options = default;
        options.Size = (nuint)sizeof(Native.FileOptions);
        options.Overwrite = overwrite ? 1 : 0;
        return options;
    }

    private static Native.TreeOptions MakeTreeOptions(bool backup, bool overwrite)
    {
        Native.TreeOptions options = default;
        options.Size = (nuint)sizeof(Native.TreeOptions);
        options.Backup = backup ? 1 : 0;
        options.Overwrite = overwrite ? 1 : 0;
        return options;
    }

    public static void DiffFile(string oldPath, string newPath, string patchPath, bool overwrite = false,
        DiffOptions? options = null, CancellationToken cancellation = default)
    {
        using var call = new Call(options?.Progress, cancellation);
        Native.DiffOptions raw = MakeDiffOptions(options, call);
        Native.FileOptions files = MakeFileOptions(overwrite);
        Native.Error error;
        call.Check(Native.DiffFile(oldPath, newPath, patchPath, &raw, &files, &error), error);
    }

    public static void ApplyFile(string oldPath, string patchPath, string newPath, bool overwrite = false,
        ApplyOptions? options = null, CancellationToken cancellation = default)
    {
        using var call = new Call(options?.Progress, cancellation);
        Native.ApplyOptions raw = MakeApplyOptions(options, call);
        Native.FileOptions files = MakeFileOptions(overwrite);
        Native.Error error;
        call.Check(Native.ApplyFile(oldPath, patchPath, newPath, &raw, &files, &error), error);
    }

    /// <summary>Rebuilds the new file over path, journaled so that a call after a crash goes on.</summary>
    public static void ApplyInPlace(string path, string patchPath, ApplyOptions? options = null,
        CancellationToken cancellation = default)
    {
        using var call = new Call(options?.Progress, cancellation);
        Native.ApplyOptions raw = MakeApplyOptions(options, call);
        Native.InPlaceOptions inPlace = default;
        inPlace.Size = (nuint)sizeof(Native.InPlaceOptions);
        Native.Error error;
        call.Check(Native.ApplyInPlace(path, patchPath, &raw, &inPlace, &error), error);
    }

    public static PatchInfo InspectFile(string patchPath)
    {
        Native.PatchInfo info = default;
        info.Size = (nuint)sizeof(Native.PatchInfo);
        Native.Error error;
        Check(Native.InspectFile(patchPath, &info, &error), error);
        return ToInfo(info);
    }

    /// <summary>With an old file, also rebuilds the new file without keeping it.</summary>
    public static PatchInfo VerifyFile(string patchPath, string? oldPath = null)
    {
        using var call = new Call(null, default);
        Native.ApplyOptions raw = MakeApplyOptions(null, call);
        Native.PatchInfo info = default;
        info.Size = (nuint)sizeof(Native.PatchInfo);
        Native.Error error;
        call.Check(Native.VerifyFile(patchPath, oldPath, &raw, &info, &error), error);
        return ToInfo(info);
    }

    public static void DiffTree(string oldTree, string newTree, string patchPath, bool overwrite = false,
        DiffOptions? options = null, CancellationToken cancellation = default)
    {
        using var call = new Call(options?.Progress, cancellation);
        Native.DiffOptions raw = MakeDiffOptions(options, call);
        Native.TreeOptions trees = MakeTreeOptions(false, overwrite);
        Native.Error error;
        call.Check(Native.DiffTree(oldTree, newTree, patchPath, &raw, &trees, &error), error);
    }

    public static void ApplyTree(string tree, string patchPath, bool backup = false, ApplyOptions? options = null,
        CancellationToken cancellation = default)
    {
        using var call = new Call(options?.Progress, cancellation);
        Native.ApplyOptions raw = MakeApplyOptions(options, call);
        Native.TreeOptions trees = MakeTreeOptions(backup, false);
        Native.Error error;
        call.Check(Native.ApplyTree(tree, patchPath, &raw, &trees, &error), error);
    }

    public static void RollbackTree(string tree)
    {
        Native.Error error;
        Check(Native.RollbackTree(tree, null, &error), error);
    }

    public static TreeInfo InspectTree(string patchPath)
    {
        Native.TreeInfo info = default;
        info.Size = (nuint)sizeof(Native.TreeInfo);
        Native.PatchInfo inner = default;
        inner.Size = (nuint)sizeof(Native.PatchInfo);
        Native.Error error;
        Check(Native.InspectTree(patchPath, &info, &inner, &error), error);
        return ToTreeInfo(info, inner);
    }

    /// <summary>With an old tree, also rebuilds what ApplyTree would without writing it.</summary>
    public static TreeInfo VerifyTree(string patchPath, string? oldTree = null)
    {
        using var call = new Call(null, default);
        Native.ApplyOptions raw = MakeApplyOptions(null, call);
        Native.TreeInfo info = default;
        info.Size = (nuint)sizeof(Native.TreeInfo);
        Native.PatchInfo inner = default;
        inner.Size = (nuint)sizeof(Native.PatchInfo);
        Native.Error error;
        call.Check(Native.VerifyTree(patchPath, oldTree, &raw, &info, &inner, &error), error);
        return ToTreeInfo(info, inner);
    }
}
