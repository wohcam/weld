using System;
using System.Reflection;
using System.Runtime.InteropServices;

namespace Weld;

internal static unsafe partial class Native
{
    private const string Library = "weld";

    static Native()
    {
        // WELD_LIBRARY names the library to load instead of the one the usual search finds.
        NativeLibrary.SetDllImportResolver(typeof(Native).Assembly, Resolve);
    }

    private static IntPtr Resolve(string name, Assembly assembly, DllImportSearchPath? path)
    {
        string? given = Environment.GetEnvironmentVariable("WELD_LIBRARY");
        if (name == Library && !string.IsNullOrEmpty(given))
        {
            return NativeLibrary.Load(given);
        }
        return IntPtr.Zero;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct Error
    {
        public int Code;
        public ulong Offset;
        public fixed byte Detail[512];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct ProgressReport
    {
        public int Phase;
        public ulong Done;
        public ulong Total;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct DiffOptions
    {
        public nuint Size;
        public int Profile;
        public int Level;
        public int WindowLog;
        public int Codec;
        public int Threads;
        public ulong MemoryBudget;
        public int ExecutableAware;
        public int TransformStreams;
        public delegate* unmanaged<IntPtr, ProgressReport*, int> Progress;
        public IntPtr ProgressContext;
        public IntPtr Cancel;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct ApplyOptions
    {
        public nuint Size;
        public ulong MemoryLimit;
        public int VerifyOld;
        public int Threads;
        public delegate* unmanaged<IntPtr, ProgressReport*, int> Progress;
        public IntPtr ProgressContext;
        public IntPtr Cancel;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct FileOptions
    {
        public nuint Size;
        public int Overwrite;
        public int Flush;
        public int MapOld;
        public int Resume;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct InPlaceOptions
    {
        public nuint Size;
        public ulong ScratchBudget;
        public int Flush;
        public IntPtr Journal;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct TreeOptions
    {
        public nuint Size;
        public int Backup;
        public int Flush;
        public int Times;
        public int Overwrite;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct PatchInfo
    {
        public nuint Size;
        public uint Version;
        public uint HashSize;
        public ulong OldSize;
        public ulong NewSize;
        public fixed byte OldHash[32];
        public fixed byte NewHash[32];
        public ulong Chunks;
        public ulong Memory;
        public int ExecutableAware;
        public int ExecutableFormat;
        public int InstructionSet;
        public ulong ExecutableElements;
        public ulong MapBlocks;
        public ulong ChangedFields;
        public ulong ExecutableRules;
        public ulong CompressedStreams;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct TreeInfo
    {
        public nuint Size;
        public ulong Files;
        public ulong Folders;
        public ulong Links;
        public ulong Kept;
        public ulong Copied;
        public ulong Rebuilt;
        public ulong Removed;
        public ulong Read;
        public PatchInfo Patch;
    }

    [LibraryImport(Library, EntryPoint = "weld_version")]
    internal static partial byte* Version();

    [LibraryImport(Library, EntryPoint = "weld_diff_options_init")]
    internal static partial void DiffOptionsInit(DiffOptions* options);

    [LibraryImport(Library, EntryPoint = "weld_apply_options_init")]
    internal static partial void ApplyOptionsInit(ApplyOptions* options);

    [LibraryImport(Library, EntryPoint = "weld_file_options_init")]
    internal static partial void FileOptionsInit(FileOptions* options);

    [LibraryImport(Library, EntryPoint = "weld_in_place_options_init")]
    internal static partial void InPlaceOptionsInit(InPlaceOptions* options);

    [LibraryImport(Library, EntryPoint = "weld_tree_options_init")]
    internal static partial void TreeOptionsInit(TreeOptions* options);

    [LibraryImport(Library, EntryPoint = "weld_cancel_create")]
    internal static partial IntPtr CancelCreate();

    [LibraryImport(Library, EntryPoint = "weld_cancel_request")]
    internal static partial void CancelRequest(IntPtr cancel);

    [LibraryImport(Library, EntryPoint = "weld_cancel_destroy")]
    internal static partial void CancelDestroy(IntPtr cancel);

    [LibraryImport(Library, EntryPoint = "weld_free")]
    internal static partial void Free(IntPtr buffer);

    [LibraryImport(Library, EntryPoint = "weld_inspect")]
    internal static partial int Inspect(byte* patch, nuint size, PatchInfo* info, Error* error);

    [LibraryImport(Library, EntryPoint = "weld_verify")]
    internal static partial int Verify(byte* patch, nuint size, ApplyOptions* options, PatchInfo* info, Error* error);

    [LibraryImport(Library, EntryPoint = "weld_apply")]
    internal static partial int Apply(byte* old, nuint oldSize, byte* patch, nuint patchSize, byte* output,
        nuint outputSize, ApplyOptions* options, Error* error);

    [LibraryImport(Library, EntryPoint = "weld_diff_buffer")]
    internal static partial int DiffBuffer(byte* old, nuint oldSize, byte* next, nuint newSize, IntPtr* patch,
        nuint* patchSize, DiffOptions* options, Error* error);

    [LibraryImport(Library, EntryPoint = "weld_inspect_file", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int InspectFile(string patch, PatchInfo* info, Error* error);

    [LibraryImport(Library, EntryPoint = "weld_verify_file", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int VerifyFile(string patch, string? old, ApplyOptions* options, PatchInfo* info,
        Error* error);

    [LibraryImport(Library, EntryPoint = "weld_apply_file", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int ApplyFile(string old, string patch, string next, ApplyOptions* options,
        FileOptions* fileOptions, Error* error);

    [LibraryImport(Library, EntryPoint = "weld_apply_in_place", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int ApplyInPlace(string file, string patch, ApplyOptions* options,
        InPlaceOptions* inPlace, Error* error);

    [LibraryImport(Library, EntryPoint = "weld_diff_file", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int DiffFile(string old, string next, string patch, DiffOptions* options,
        FileOptions* fileOptions, Error* error);

    [LibraryImport(Library, EntryPoint = "weld_diff_tree", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int DiffTree(string old, string next, string patch, DiffOptions* options,
        TreeOptions* treeOptions, Error* error);

    [LibraryImport(Library, EntryPoint = "weld_apply_tree", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int ApplyTree(string tree, string patch, ApplyOptions* options, TreeOptions* treeOptions,
        Error* error);

    [LibraryImport(Library, EntryPoint = "weld_rollback_tree", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int RollbackTree(string tree, TreeOptions* treeOptions, Error* error);

    [LibraryImport(Library, EntryPoint = "weld_inspect_tree", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int InspectTree(string patch, TreeInfo* info, Error* error);

    [LibraryImport(Library, EntryPoint = "weld_verify_tree", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int VerifyTree(string patch, string? old, ApplyOptions* options, TreeInfo* info,
        Error* error);
}
