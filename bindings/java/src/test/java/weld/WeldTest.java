package weld;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.List;
import java.util.Random;
import java.util.stream.Stream;

/** Runs the binding's checks; exits nonzero when one fails. */
public final class WeldTest {
    private static int failures;

    private static void check(boolean ok, String what) {
        if (!ok) {
            System.err.println("FAILED: " + what);
            ++failures;
        }
    }

    private static Weld.ErrorCode codeOf(Runnable call) {
        try {
            call.run();
        } catch (Weld.WeldException e) {
            return e.code;
        }
        return null;
    }

    static byte[] sample(int size, long seed) {
        Random random = new Random(seed);
        byte[] out = new byte[size];
        for (int i = 0; i < size; ++i) {
            out[i] = (byte) random.nextInt(64);
        }
        return out;
    }

    static byte[] edited(byte[] data, long seed) {
        Random random = new Random(seed);
        byte[] out = data;
        for (int i = 0; i < 20; ++i) {
            int at = random.nextInt(out.length);
            byte[] run = new byte[1 + random.nextInt(30)];
            Arrays.fill(run, (byte) random.nextInt(256));
            ByteArrayOutputStream joined = new ByteArrayOutputStream();
            joined.write(out, 0, at);
            joined.write(run, 0, run.length);
            joined.write(out, at + 1, out.length - at - 1);
            out = joined.toByteArray();
        }
        return out;
    }

    public static void main(String[] args) throws IOException {
        byte[] old = sample(400_000, 1);
        byte[] next = edited(old, 2);

        byte[] patch = Weld.diff(old, next, null);
        check(patch.length < next.length / 10, "patch size");
        check(Arrays.equals(Weld.apply(old, patch, null), next), "apply");
        Weld.PatchInfo info = Weld.inspect(patch);
        check(info.oldSize() == old.length && info.newSize() == next.length, "inspect");
        check(Weld.verify(patch).newSize() == next.length, "verify");
        Weld.DiffOptions single = new Weld.DiffOptions();
        single.threads = 1;
        check(Arrays.equals(Weld.diff(old, next, single), patch), "same patch on one thread");
        check(!Weld.version().isEmpty(), "version");
        Weld.Phase[] seen = new Weld.Phase[1];
        check(!Weld.report((phase, done, total) -> {
            seen[0] = phase;
            return false;
        }, 99, 1, 2) && seen[0] == Weld.Phase.UNKNOWN, "an unknown phase goes on");
        check(Weld.ErrorCode.of(99) == Weld.ErrorCode.UNKNOWN && Weld.ErrorCode.of(12) == Weld.ErrorCode.INTERNAL,
            "an unknown error code");

        check(codeOf(() -> Weld.inspect("not a patch at all".getBytes())) == Weld.ErrorCode.INVALID_PATCH, "bad patch");
        byte[] wrong = old.clone();
        wrong[11] ^= 1;
        check(codeOf(() -> Weld.apply(wrong, patch, null)) == Weld.ErrorCode.OLD_MISMATCH, "wrong old file");
        Weld.ApplyOptions limited = new Weld.ApplyOptions();
        limited.memoryLimit = Weld.inspect(patch).newSize() - 1;
        check(codeOf(() -> Weld.apply(old, patch, limited)) == Weld.ErrorCode.LIMITS, "a new file over the limit");
        Weld.Cancel closed = new Weld.Cancel();
        closed.close();
        closed.request();
        Weld.ApplyOptions withClosed = new Weld.ApplyOptions();
        withClosed.cancel = closed;
        boolean refused = false;
        try {
            Weld.apply(old, patch, withClosed);
        } catch (IllegalStateException e) {
            refused = true;
        }
        check(refused, "a closed cancel is refused");

        List<Weld.Phase> phases = new ArrayList<>();
        Weld.DiffOptions watched = new Weld.DiffOptions();
        watched.progress = (phase, done, total) -> {
            phases.add(phase);
            return false;
        };
        Weld.diff(old, next, watched);
        check(phases.get(0) == Weld.Phase.SEARCH && phases.get(phases.size() - 1) == Weld.Phase.CHECK, "progress");
        Weld.DiffOptions stopping = new Weld.DiffOptions();
        stopping.progress = (phase, done, total) -> true;
        check(codeOf(() -> Weld.diff(old, next, stopping)) == Weld.ErrorCode.CANCELLED, "progress stops");
        Weld.DiffOptions throwing = new Weld.DiffOptions();
        throwing.progress = (phase, done, total) -> {
            throw new IllegalStateException("from the listener");
        };
        try {
            Weld.diff(old, next, throwing);
            check(false, "listener exception");
        } catch (IllegalStateException expected) {
            // The listener's own exception reaches the caller.
        }
        try (Weld.Cancel cancel = new Weld.Cancel()) {
            Thread other = new Thread(cancel::request);
            other.start();
            try {
                other.join();
            } catch (InterruptedException e) {
                throw new IllegalStateException(e);
            }
            Weld.ApplyOptions cancelled = new Weld.ApplyOptions();
            cancelled.cancel = cancel;
            check(codeOf(() -> Weld.apply(old, patch, cancelled)) == Weld.ErrorCode.CANCELLED, "cancel");
        }

        Path root = Files.createTempDirectory("weld-java");
        try {
            files(root);
        } finally {
            try (Stream<Path> walk = Files.walk(root)) {
                walk.sorted(Comparator.reverseOrder()).forEach(p -> p.toFile().delete());
            }
        }
        if (failures != 0) {
            System.exit(1);
        }
        System.out.println("all Java binding checks passed");
    }

    private static void files(Path root) throws IOException {
        byte[] old = sample(100_000, 3);
        byte[] next = edited(old, 4);
        Files.write(root.resolve("old"), old);
        Files.write(root.resolve("new"), next);
        String o = root.resolve("old").toString(), n = root.resolve("new").toString(), p = root.resolve("patch").toString();
        Weld.diffFile(o, n, p, false, null);
        check(codeOf(() -> Weld.diffFile(o, n, p, false, null)) == Weld.ErrorCode.EXISTS, "patch exists");
        check(Weld.inspectFile(p).newSize() == next.length, "inspect file");
        Weld.verifyFile(p, o);
        String rebuilt = root.resolve("rebuilt").toString();
        Weld.applyFile(o, p, rebuilt, false, null);
        check(Arrays.equals(Files.readAllBytes(Path.of(rebuilt)), next), "apply file");
        Weld.applyInPlace(o, p, null);
        check(Arrays.equals(Files.readAllBytes(Path.of(o)), next), "apply in place");

        byte[] a = sample(50_000, 5), b = sample(30_000, 6);
        for (String tree : new String[] {"old-tree", "work"}) {
            Files.createDirectories(root.resolve(tree).resolve("sub"));
            Files.write(root.resolve(tree).resolve("a.bin"), a);
            Files.write(root.resolve(tree).resolve("sub").resolve("b.bin"), b);
        }
        Files.createDirectories(root.resolve("new-tree").resolve("moved"));
        Files.write(root.resolve("new-tree").resolve("a.bin"), edited(a, 7));
        Files.write(root.resolve("new-tree").resolve("moved").resolve("b.bin"), b);
        String treePatch = root.resolve("tree.weld").toString(), work = root.resolve("work").toString();
        Weld.diffTree(root.resolve("old-tree").toString(), root.resolve("new-tree").toString(), treePatch, false, null);
        Weld.TreeInfo info = Weld.inspectTree(treePatch);
        check(info.files() == 2 && info.copied() == 1, "inspect tree");
        Weld.verifyTree(treePatch, work);
        Weld.applyTree(work, treePatch, true, null);
        check(Arrays.equals(Files.readAllBytes(root.resolve("work").resolve("moved").resolve("b.bin")), b), "apply tree");
        Weld.rollbackTree(work);
        check(Arrays.equals(Files.readAllBytes(root.resolve("work").resolve("sub").resolve("b.bin")), b), "rollback");
    }
}
