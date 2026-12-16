using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Threading;
using Weld;
using Xunit;

public class DeltaTests
{
    private static byte[] Sample(int size, int seed)
    {
        var random = new Random(seed);
        var data = new byte[size];
        for (int i = 0; i < size; ++i)
        {
            data[i] = (byte)random.Next(64);
        }
        return data;
    }

    private static byte[] Edited(byte[] data, int seed)
    {
        var random = new Random(seed);
        var output = new List<byte>(data);
        for (int i = 0; i < 20; ++i)
        {
            int at = random.Next(output.Count);
            output.RemoveAt(at);
            output.InsertRange(at, Enumerable.Repeat((byte)random.Next(256), 1 + random.Next(30)));
        }
        return output.ToArray();
    }

    private static readonly byte[] Old = Sample(400_000, 1);
    private static readonly byte[] New = Edited(Old, 2);

    [Fact]
    public void RoundTrip()
    {
        byte[] patch = Delta.Diff(Old, New);
        Assert.True(patch.Length < New.Length / 10);
        Assert.Equal(New, Delta.Apply(Old, patch));
        PatchInfo info = Delta.Inspect(patch);
        Assert.Equal((ulong)Old.Length, info.OldSize);
        Assert.Equal((ulong)New.Length, info.NewSize);
        Assert.Equal(info, Delta.Verify(patch) with { OldHash = info.OldHash, NewHash = info.NewHash });
        Assert.Equal(patch, Delta.Diff(Old, New, new DiffOptions { Threads = 1 }));
        var output = new byte[New.Length];
        Delta.ApplyInto(Old, patch, output, new ApplyOptions { Threads = 2 });
        Assert.Equal(New, output);
        Assert.NotEmpty(Delta.Version);
    }

    [Fact]
    public void Errors()
    {
        var error = Assert.Throws<WeldException>(() => Delta.Inspect(new byte[] { 1, 2, 3, 4, 5, 6, 7, 8 }));
        Assert.Equal(ErrorCode.InvalidPatch, error.Code);
        byte[] patch = Delta.Diff(Old, New);
        byte[] wrong = (byte[])Old.Clone();
        wrong[9] ^= 1;
        error = Assert.Throws<WeldException>(() => Delta.Apply(wrong, patch));
        Assert.Equal(ErrorCode.OldMismatch, error.Code);
        Assert.NotEmpty(error.Detail);
        var limited = new ApplyOptions { MemoryLimit = (ulong)New.Length - 1 };
        error = Assert.Throws<WeldException>(() => Delta.Apply(Old, patch, limited));
        Assert.Equal(ErrorCode.Limits, error.Code);
    }

    [Fact]
    public void ProgressAndCancellation()
    {
        var seen = new List<Progress>();
        Delta.Diff(Old, New, new DiffOptions { Progress = seen.Add });
        Assert.Equal(Phase.Search, seen[0].Phase);
        Assert.Equal(Phase.Check, seen[^1].Phase);
        Assert.Equal((ulong)New.Length, seen[^1].Done);

        using var source = new CancellationTokenSource();
        var error = Assert.Throws<WeldException>(() =>
            Delta.Diff(Old, New, new DiffOptions { Progress = _ => source.Cancel() }, source.Token));
        Assert.Equal(ErrorCode.Cancelled, error.Code);

        var thrown = Assert.Throws<AggregateException>(() =>
            Delta.Diff(Old, New, new DiffOptions { Progress = _ => throw new InvalidOperationException("stop") }));
        Assert.IsType<InvalidOperationException>(thrown.InnerException);
    }

    [Fact]
    public void FilesAndTrees()
    {
        string root = Path.Combine(Path.GetTempPath(), "weld-cs-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(root);
        try
        {
            string At(params string[] parts) => Path.Combine(new[] { root }.Concat(parts).ToArray());
            byte[] old = Sample(100_000, 3), next = Edited(Sample(100_000, 3), 4);
            File.WriteAllBytes(At("old"), old);
            File.WriteAllBytes(At("new"), next);
            Delta.DiffFile(At("old"), At("new"), At("patch"));
            Assert.Equal(ErrorCode.Exists,
                Assert.Throws<WeldException>(() => Delta.DiffFile(At("old"), At("new"), At("patch"))).Code);
            Assert.Equal((ulong)next.Length, Delta.InspectFile(At("patch")).NewSize);
            Delta.VerifyFile(At("patch"), At("old"));
            Delta.ApplyFile(At("old"), At("patch"), At("rebuilt"));
            Assert.Equal(next, File.ReadAllBytes(At("rebuilt")));
            Delta.ApplyInPlace(At("old"), At("patch"));
            Assert.Equal(next, File.ReadAllBytes(At("old")));

            byte[] a = Sample(50_000, 5), b = Sample(30_000, 6);
            foreach (string tree in new[] { "old-tree", "work" })
            {
                Directory.CreateDirectory(At(tree, "sub"));
                File.WriteAllBytes(At(tree, "a.bin"), a);
                File.WriteAllBytes(At(tree, "sub", "b.bin"), b);
            }
            Directory.CreateDirectory(At("new-tree", "moved"));
            File.WriteAllBytes(At("new-tree", "a.bin"), Edited(a, 7));
            File.WriteAllBytes(At("new-tree", "moved", "b.bin"), b);
            Delta.DiffTree(At("old-tree"), At("new-tree"), At("tree.weld"));
            TreeInfo info = Delta.InspectTree(At("tree.weld"));
            Assert.Equal(2UL, info.Files);
            Assert.Equal(1UL, info.Copied);
            Delta.VerifyTree(At("tree.weld"), At("work"));
            Delta.ApplyTree(At("work"), At("tree.weld"), backup: true);
            Assert.Equal(b, File.ReadAllBytes(At("work", "moved", "b.bin")));
            Delta.RollbackTree(At("work"));
            Assert.Equal(b, File.ReadAllBytes(At("work", "sub", "b.bin")));
        }
        finally
        {
            Directory.Delete(root, true);
        }
    }
}
