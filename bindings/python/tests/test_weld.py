import os
import random
import tempfile
import threading
import unittest
from pathlib import Path

import weld


def sample(size: int, seed: int) -> bytes:
    generator = random.Random(seed)
    return bytes(generator.randrange(64) for _ in range(size))


def edited(data: bytes, seed: int) -> bytes:
    generator = random.Random(seed)
    out = bytearray(data)
    for _ in range(20):
        at = generator.randrange(len(out))
        out[at:at + 1] = bytes([generator.randrange(256)]) * generator.randrange(1, 40)
    return bytes(out)


class Buffers(unittest.TestCase):
    old = sample(400_000, 1)
    new = edited(old, 2)

    def test_round_trip(self):
        patch = weld.diff(self.old, self.new)
        self.assertLess(len(patch), len(self.new) // 10)
        self.assertEqual(bytes(weld.apply(self.old, patch)), self.new)
        info = weld.inspect(patch)
        self.assertEqual((info.old_size, info.new_size), (len(self.old), len(self.new)))
        self.assertEqual(weld.verify(patch).new_size, len(self.new))
        self.assertEqual(weld.diff(bytearray(self.old), memoryview(self.new), threads=1), patch)

    def test_apply_into_a_buffer(self):
        patch = weld.diff(self.old, self.new, profile="fast")
        out = bytearray(len(self.new))
        weld.apply_into(memoryview(bytearray(self.old)), patch, out, threads=2)
        self.assertEqual(bytes(out), self.new)

    def test_errors(self):
        with self.assertRaises(weld.WeldError) as raised:
            weld.inspect(b"not a patch at all")
        self.assertEqual(raised.exception.code, weld.ErrorCode.INVALID_PATCH)
        patch = weld.diff(self.old, self.new)
        wrong = bytearray(self.old)
        wrong[5] ^= 1
        with self.assertRaises(weld.WeldError) as raised:
            weld.apply(wrong, patch)
        self.assertEqual(raised.exception.code, weld.ErrorCode.OLD_MISMATCH)
        self.assertTrue(raised.exception.detail)
        with self.assertRaises(weld.WeldError) as raised:
            weld.apply(self.old, patch, memory_limit=len(self.new) - 1)
        self.assertEqual(raised.exception.code, weld.ErrorCode.LIMITS)

    def test_progress_and_cancel(self):
        seen = []
        weld.diff(self.old, self.new, progress=seen.append)
        self.assertEqual(seen[0].phase, weld.Phase.SEARCH)
        self.assertEqual(seen[-1].phase, weld.Phase.CHECK)
        self.assertEqual(seen[-1].done, len(self.new))
        with self.assertRaises(weld.WeldError) as raised:
            weld.diff(self.old, self.new, progress=lambda progress: True)
        self.assertEqual(raised.exception.code, weld.ErrorCode.CANCELLED)

        cancel = weld.Cancel()
        thread = threading.Thread(target=cancel.request)
        thread.start()
        thread.join()
        with self.assertRaises(weld.WeldError) as raised:
            weld.apply(self.old, weld.diff(self.old, self.new), cancel=cancel)
        self.assertEqual(raised.exception.code, weld.ErrorCode.CANCELLED)

    def test_an_exception_from_progress_is_raised(self):
        def fail(progress):
            raise KeyError("from the callback")

        with self.assertRaises(KeyError):
            weld.diff(self.old, self.new, progress=fail)


    def test_an_unknown_phase_goes_on(self):
        seen = []
        call = weld._Call(lambda progress: seen.append(progress), None)
        reported = weld._Progress(phase=99, done=1, total=2)
        self.assertEqual(call.function(None, weld.ctypes.pointer(reported)), 0)
        self.assertIsNone(call.raised)
        self.assertEqual(seen, [weld.Progress(99, 1, 2)])


class Files(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.root = Path(self.folder.name)

    def tearDown(self):
        self.folder.cleanup()

    def test_files_and_in_place(self):
        old, new = sample(100_000, 3), edited(sample(100_000, 3), 4)
        (self.root / "old").write_bytes(old)
        (self.root / "new").write_bytes(new)
        weld.diff_file(self.root / "old", self.root / "new", self.root / "patch")
        with self.assertRaises(weld.WeldError) as raised:
            weld.diff_file(self.root / "old", self.root / "new", self.root / "patch")
        self.assertEqual(raised.exception.code, weld.ErrorCode.EXISTS)
        self.assertEqual(weld.inspect_file(self.root / "patch").new_size, len(new))
        self.assertEqual(weld.verify_file(self.root / "patch", self.root / "old").new_size, len(new))
        weld.apply_file(self.root / "old", self.root / "patch", self.root / "rebuilt")
        self.assertEqual((self.root / "rebuilt").read_bytes(), new)
        weld.apply_in_place(self.root / "old", self.root / "patch")
        self.assertEqual((self.root / "old").read_bytes(), new)

    def test_trees(self):
        a, b = sample(50_000, 5), sample(30_000, 6)
        for tree in ("old", "work"):
            (self.root / tree / "sub").mkdir(parents=True)
            (self.root / tree / "a.bin").write_bytes(a)
            (self.root / tree / "sub" / "b.bin").write_bytes(b)
        (self.root / "new" / "moved").mkdir(parents=True)
        (self.root / "new" / "a.bin").write_bytes(edited(a, 7))
        (self.root / "new" / "moved" / "b.bin").write_bytes(b)
        weld.diff_tree(self.root / "old", self.root / "new", self.root / "tree.weld")
        info = weld.inspect_tree(self.root / "tree.weld")
        self.assertEqual((info.files, info.copied), (2, 1))
        weld.verify_tree(self.root / "tree.weld", self.root / "work")
        phases = set()
        weld.apply_tree(self.root / "work", self.root / "tree.weld", backup=True,
                        progress=lambda progress: phases.add(progress.phase))
        self.assertTrue({weld.Phase.STAGE, weld.Phase.COMMIT} <= phases)
        self.assertEqual((self.root / "work" / "moved" / "b.bin").read_bytes(), b)
        weld.rollback_tree(self.root / "work")
        self.assertEqual((self.root / "work" / "sub" / "b.bin").read_bytes(), b)
        self.assertFalse((self.root / "work" / "moved").exists())


if __name__ == "__main__":
    unittest.main()
