package weld;

import java.nio.charset.StandardCharsets;

/**
 * Binary diff and patch through the C interface of the weld shared library, by way of the weld_jni library. Calls
 * may run on any thread. A progress listener runs on weld's threads, never twice at once for one call; returning true
 * from it stops the call, as does a {@link Cancel} requested from any thread.
 */
public final class Weld {
    static {
        String given = System.getenv("WELD_JNI_LIBRARY");
        if (given != null && !given.isEmpty()) {
            System.load(given);
        } else {
            System.loadLibrary("weld_jni");
        }
    }

    private Weld() {}

    /** In the order of the C interface's WELD_ERROR_ codes from 1; UNKNOWN stands for one a later library adds. */
    public enum ErrorCode {
        INVALID_PATCH, UNSUPPORTED, LIMITS, OLD_MISMATCH, NEW_MISMATCH, IO, EXISTS, CANCELLED, OUT_OF_MEMORY,
        INVALID_ARGUMENT, BUSY, INTERNAL, UNKNOWN;

        static ErrorCode of(int code) {
            return code >= 1 && code < values().length ? values()[code - 1] : UNKNOWN;
        }
    }

    /** In the order of the C interface's WELD_PHASE_ values; UNKNOWN stands for one a later library adds. */
    public enum Phase {
        SEARCH, ENCODE, CHECK, REBUILD, WRITE, SCAN, STAGE, COMMIT, UNKNOWN;

        static Phase of(int phase) {
            return phase >= 0 && phase < values().length - 1 ? values()[phase] : UNKNOWN;
        }
    }

    /** In the order of the C interface's WELD_PROFILE_ values. */
    public enum Profile { BALANCED, FAST, MAX }

    /** In the order of the C interface's WELD_CODEC_ values, which start at 1. */
    public enum Codec { ZSTD, LZMA2, LZ4, RAW }

    public static final class WeldException extends RuntimeException {
        private static final long serialVersionUID = 1L;
        public final ErrorCode code;
        /** Bytes of the patch read when the error was found; 0 when the patch is not involved. */
        public final long offset;
        public final String detail;

        WeldException(int code, long offset, String detail) {
            super(ErrorCode.of(code) + ": " + detail);
            this.code = ErrorCode.of(code);
            this.offset = offset;
            this.detail = detail;
        }
    }

    @FunctionalInterface
    public interface ProgressListener {
        /** Returns true to stop the call. */
        boolean report(Phase phase, long done, long total);
    }

    /**
     * Stops the calls given it, from any thread. Once requested, it stays requested. Closing it while calls use it
     * frees it once they end.
     */
    public static final class Cancel implements AutoCloseable {
        private long handle = cancelCreate();
        private int users;
        private boolean closed;

        public synchronized void request() {
            if (handle != 0) {
                cancelRequest(handle);
            }
        }

        synchronized long acquire() {
            if (closed) {
                throw new IllegalStateException("the cancel is closed");
            }
            ++users;
            return handle;
        }

        synchronized void release() {
            if (--users == 0 && closed) {
                destroy();
            }
        }

        @Override
        public synchronized void close() {
            closed = true;
            if (users == 0) {
                destroy();
            }
        }

        private void destroy() {
            if (handle != 0) {
                cancelDestroy(handle);
                handle = 0;
            }
        }
    }

    /** A call's hold on its cancel, if it has one. */
    private static final class Held implements AutoCloseable {
        private final Cancel cancel;
        final long handle;

        Held(Cancel cancel) {
            this.cancel = cancel;
            this.handle = cancel != null ? cancel.acquire() : 0;
        }

        @Override
        public void close() {
            if (cancel != null) {
                cancel.release();
            }
        }
    }

    public static final class DiffOptions {
        public Profile profile = Profile.BALANCED;
        /** 1 to 22, or 0 for the profile's. */
        public int level;
        /** LZMA2 for the max profile and zstd for the others unless set. */
        public Codec codec;
        /** 0 uses every core. */
        public int threads;
        public long memoryBudget;
        public boolean executableAware = true;
        public boolean transformStreams = true;
        public ProgressListener progress;
        public Cancel cancel;

        int codecNumber() {
            return codec != null ? codec.ordinal() + 1 : 0;
        }
    }

    public static final class ApplyOptions {
        /** 0 uses every core. */
        public int threads;
        /** Heap bytes apply may allocate, or 0 for a safe share of physical memory. */
        public long memoryLimit;
        public boolean verifyOld = true;
        public ProgressListener progress;
        public Cancel cancel;
    }

    public record PatchInfo(int version, long oldSize, long newSize, byte[] oldHash, byte[] newHash, int hashSize,
            long chunks, long memory, boolean executableAware, int executableFormat, int instructionSet,
            long executableElements, long mapBlocks, long changedFields, long executableRules,
            long compressedStreams) {}

    public record TreeInfo(long files, long folders, long links, long kept, long copied, long rebuilt, long removed,
            long read, PatchInfo patch) {}

    private static long[] diffSettings(DiffOptions o, long cancel) {
        return new long[] {o.profile.ordinal(), o.level, o.codecNumber(), o.threads, o.memoryBudget,
            o.executableAware ? 1 : 0, o.transformStreams ? 1 : 0, cancel};
    }

    // A path as the C interface takes it: UTF-8 with a zero byte at the end, or null.
    private static byte[] utf8(String path) {
        if (path == null) {
            return null;
        }
        byte[] text = path.getBytes(StandardCharsets.UTF_8);
        byte[] out = new byte[text.length + 1];
        System.arraycopy(text, 0, out, 0, text.length);
        return out;
    }

    // Called by weld_jni on weld's threads.
    static boolean report(ProgressListener listener, int phase, long done, long total) {
        return listener.report(Phase.of(phase), done, total);
    }

    private static long[] applySettings(ApplyOptions o, long cancel) {
        return new long[] {o.threads, o.memoryLimit, o.verifyOld ? 1 : 0, cancel};
    }

    public static native String version();

    /** A patch that turns oldData into newData. */
    public static byte[] diff(byte[] oldData, byte[] newData, DiffOptions options) {
        DiffOptions o = options != null ? options : new DiffOptions();
        try (Held held = new Held(o.cancel)) {
            return diffBuffer(oldData, newData, diffSettings(o, held.handle), o.progress);
        }
    }

    public static PatchInfo inspect(byte[] patch) {
        return inspectBuffer(patch);
    }

    /** Checks what of the patch does not need the old file. */
    public static PatchInfo verify(byte[] patch) {
        return verifyBuffer(patch);
    }

    /** The new file that the patch makes from oldData. */
    public static byte[] apply(byte[] oldData, byte[] patch, ApplyOptions options) {
        ApplyOptions o = options != null ? options : new ApplyOptions();
        try (Held held = new Held(o.cancel)) {
            byte[] out = new byte[Math.toIntExact(applySize(patch, applySettings(o, held.handle)))];
            applyBuffer(oldData, patch, out, applySettings(o, held.handle), o.progress);
            return out;
        }
    }

    public static void diffFile(String oldPath, String newPath, String patchPath, boolean overwrite,
            DiffOptions options) {
        DiffOptions o = options != null ? options : new DiffOptions();
        try (Held held = new Held(o.cancel)) {
            diffFile(utf8(oldPath), utf8(newPath), utf8(patchPath), overwrite, diffSettings(o, held.handle),
                o.progress);
        }
    }

    public static void applyFile(String oldPath, String patchPath, String newPath, boolean overwrite,
            ApplyOptions options) {
        ApplyOptions o = options != null ? options : new ApplyOptions();
        try (Held held = new Held(o.cancel)) {
            applyFile(utf8(oldPath), utf8(patchPath), utf8(newPath), overwrite, applySettings(o, held.handle),
                o.progress);
        }
    }

    /** Rebuilds the new file over path, journaled so that a call after a crash goes on. */
    public static void applyInPlace(String path, String patchPath, ApplyOptions options) {
        ApplyOptions o = options != null ? options : new ApplyOptions();
        try (Held held = new Held(o.cancel)) {
            applyInPlace(utf8(path), utf8(patchPath), applySettings(o, held.handle), o.progress);
        }
    }

    public static void diffTree(String oldTree, String newTree, String patchPath, boolean overwrite,
            DiffOptions options) {
        DiffOptions o = options != null ? options : new DiffOptions();
        try (Held held = new Held(o.cancel)) {
            diffTree(utf8(oldTree), utf8(newTree), utf8(patchPath), overwrite, diffSettings(o, held.handle),
                o.progress);
        }
    }

    public static void applyTree(String tree, String patchPath, boolean backup, ApplyOptions options) {
        ApplyOptions o = options != null ? options : new ApplyOptions();
        try (Held held = new Held(o.cancel)) {
            applyTree(utf8(tree), utf8(patchPath), backup, applySettings(o, held.handle), o.progress);
        }
    }

    public static PatchInfo inspectFile(String patchPath) {
        return inspectFile(utf8(patchPath));
    }

    /** With an old file (or null), also rebuilds the new file without keeping it. */
    public static PatchInfo verifyFile(String patchPath, String oldPath) {
        return verifyFile(utf8(patchPath), utf8(oldPath));
    }

    public static void rollbackTree(String tree) {
        rollbackTree(utf8(tree));
    }

    public static TreeInfo inspectTree(String patchPath) {
        return inspectTree(utf8(patchPath));
    }

    /** With an old tree (or null), also rebuilds what applyTree would without writing it. */
    public static TreeInfo verifyTree(String patchPath, String oldTree) {
        return verifyTree(utf8(patchPath), utf8(oldTree));
    }

    private static native PatchInfo inspectFile(byte[] patchPath);

    private static native PatchInfo verifyFile(byte[] patchPath, byte[] oldPath);

    private static native void rollbackTree(byte[] tree);

    private static native TreeInfo inspectTree(byte[] patchPath);

    private static native TreeInfo verifyTree(byte[] patchPath, byte[] oldTree);

    private static native long cancelCreate();

    private static native void cancelRequest(long handle);

    private static native void cancelDestroy(long handle);

    private static native byte[] diffBuffer(byte[] oldData, byte[] newData, long[] settings, ProgressListener progress);

    private static native PatchInfo inspectBuffer(byte[] patch);

    private static native PatchInfo verifyBuffer(byte[] patch);

    private static native long applySize(byte[] patch, long[] settings);

    private static native void applyBuffer(byte[] oldData, byte[] patch, byte[] out, long[] settings,
            ProgressListener progress);

    private static native void diffFile(byte[] oldPath, byte[] newPath, byte[] patchPath, boolean overwrite,
            long[] settings, ProgressListener progress);

    private static native void applyFile(byte[] oldPath, byte[] patchPath, byte[] newPath, boolean overwrite,
            long[] settings, ProgressListener progress);

    private static native void applyInPlace(byte[] path, byte[] patchPath, long[] settings,
            ProgressListener progress);

    private static native void diffTree(byte[] oldTree, byte[] newTree, byte[] patchPath, boolean overwrite,
            long[] settings, ProgressListener progress);

    private static native void applyTree(byte[] tree, byte[] patchPath, boolean backup, long[] settings,
            ProgressListener progress);
}
