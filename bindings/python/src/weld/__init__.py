"""weld: binary diff and patch, through the C interface of the weld shared library.

The library is found through the WELD_LIBRARY environment variable, else next to this package, else by the system's
usual search. Calls release the GIL while weld works; progress callbacks run on weld's threads with the GIL taken.
Inputs may be bytes, bytearray, memoryview or any buffer; bytes and writable buffers are passed without a copy.
"""

from __future__ import annotations

import ctypes
import enum
import os
import sys
import threading
from dataclasses import dataclass
from typing import Callable, Optional, Union

__all__ = [
    "Cancel", "ErrorCode", "PatchInfo", "Phase", "Progress", "TreeInfo", "WeldError", "apply", "apply_file",
    "apply_in_place", "apply_into", "apply_tree", "diff", "diff_file", "diff_tree", "inspect", "inspect_file",
    "inspect_tree", "rollback_tree", "verify", "verify_file", "verify_tree", "version",
]

Buffer = Union[bytes, bytearray, memoryview]
PathLike = Union[str, "os.PathLike[str]"]


class ErrorCode(enum.IntEnum):
    INVALID_PATCH = 1
    UNSUPPORTED = 2
    LIMITS = 3
    OLD_MISMATCH = 4
    NEW_MISMATCH = 5
    IO = 6
    EXISTS = 7
    CANCELLED = 8
    OUT_OF_MEMORY = 9
    INVALID_ARGUMENT = 10
    BUSY = 11
    INTERNAL = 12


class Phase(enum.IntEnum):
    SEARCH = 0
    ENCODE = 1
    CHECK = 2
    REBUILD = 3
    WRITE = 4
    SCAN = 5
    STAGE = 6
    COMMIT = 7


class WeldError(Exception):
    def __init__(self, code: int, offset: int, detail: str):
        try:
            self.code: Union[ErrorCode, int] = ErrorCode(code)
        except ValueError:
            self.code = code
        self.offset = offset
        self.detail = detail
        super().__init__(f"{_lib.weld_error_name(code).decode()}: {detail}")


@dataclass(frozen=True)
class Progress:
    """phase is an int for a phase this module does not know, which a later library may report."""
    phase: Union[Phase, int]
    done: int
    total: int


def _phase(value: int) -> Union[Phase, int]:
    try:
        return Phase(value)
    except ValueError:
        return value


@dataclass(frozen=True)
class PatchInfo:
    version: int
    old_size: int
    new_size: int
    old_hash: bytes
    new_hash: bytes
    hash_size: int
    chunks: int
    memory: int
    executable_aware: bool
    executable_format: int
    instruction_set: int
    executable_elements: int
    map_blocks: int
    changed_fields: int
    executable_rules: int
    compressed_streams: int


@dataclass(frozen=True)
class TreeInfo:
    files: int
    folders: int
    links: int
    kept: int
    copied: int
    rebuilt: int
    removed: int
    read: int
    patch: PatchInfo


class _Error(ctypes.Structure):
    _fields_ = [("code", ctypes.c_int), ("system_error", ctypes.c_uint32), ("offset", ctypes.c_uint64),
                ("reserved", ctypes.c_uint64 * 4), ("detail", ctypes.c_char * 512)]


class _Progress(ctypes.Structure):
    _fields_ = [("phase", ctypes.c_int), ("done", ctypes.c_uint64), ("total", ctypes.c_uint64)]


_ProgressFn = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(_Progress))
_WriteFn = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint8), ctypes.c_size_t)


class _DiffOptions(ctypes.Structure):
    _fields_ = [
        ("size", ctypes.c_size_t), ("profile", ctypes.c_int), ("level", ctypes.c_int), ("window_log", ctypes.c_int),
        ("codec", ctypes.c_int), ("threads", ctypes.c_int), ("no_executable_aware", ctypes.c_int),
        ("no_transform_streams", ctypes.c_int), ("reserved", ctypes.c_int), ("progress", _ProgressFn),
        ("progress_context", ctypes.c_void_p), ("cancel", ctypes.c_void_p), ("memory_budget", ctypes.c_uint64),
    ]


class _ApplyOptions(ctypes.Structure):
    _fields_ = [
        ("size", ctypes.c_size_t), ("no_verify_old", ctypes.c_int), ("threads", ctypes.c_int),
        ("progress", _ProgressFn), ("progress_context", ctypes.c_void_p), ("cancel", ctypes.c_void_p),
        ("memory_limit", ctypes.c_uint64),
    ]


class _FileOptions(ctypes.Structure):
    _fields_ = [("size", ctypes.c_size_t), ("overwrite", ctypes.c_int), ("flush", ctypes.c_int),
                ("no_map_old", ctypes.c_int), ("resume", ctypes.c_int)]


class _InPlaceOptions(ctypes.Structure):
    _fields_ = [("size", ctypes.c_size_t), ("journal", ctypes.c_char_p), ("flush", ctypes.c_int),
                ("reserved", ctypes.c_int), ("scratch_limit", ctypes.c_uint64)]


class _TreeOptions(ctypes.Structure):
    _fields_ = [("size", ctypes.c_size_t), ("backup", ctypes.c_int), ("flush", ctypes.c_int),
                ("times", ctypes.c_int), ("overwrite", ctypes.c_int)]


class _PatchInfo(ctypes.Structure):
    _fields_ = [
        ("size", ctypes.c_size_t), ("version", ctypes.c_uint32), ("hash_size", ctypes.c_uint32),
        ("old_size", ctypes.c_uint64), ("new_size", ctypes.c_uint64), ("old_hash", ctypes.c_uint8 * 32),
        ("new_hash", ctypes.c_uint8 * 32), ("chunks", ctypes.c_uint64), ("memory", ctypes.c_uint64),
        ("executable_aware", ctypes.c_int), ("executable_format", ctypes.c_int), ("instruction_set", ctypes.c_int),
        ("executable_elements", ctypes.c_uint64), ("map_blocks", ctypes.c_uint64), ("changed_fields", ctypes.c_uint64),
        ("executable_rules", ctypes.c_uint64), ("compressed_streams", ctypes.c_uint64),
    ]


class _TreeInfo(ctypes.Structure):
    _fields_ = [
        ("size", ctypes.c_size_t), ("files", ctypes.c_uint64), ("folders", ctypes.c_uint64),
        ("links", ctypes.c_uint64), ("kept", ctypes.c_uint64), ("copied", ctypes.c_uint64),
        ("rebuilt", ctypes.c_uint64), ("removed", ctypes.c_uint64), ("read", ctypes.c_uint64),
    ]


def _load() -> ctypes.CDLL:
    names = {"win32": "weld-1.dll", "darwin": "libweld.1.dylib"}
    name = names.get(sys.platform, "libweld.so.1")
    given = os.environ.get("WELD_LIBRARY")
    if given:
        return ctypes.CDLL(given)
    beside = os.path.join(os.path.dirname(os.path.abspath(__file__)), name)
    return ctypes.CDLL(beside if os.path.exists(beside) else name)


_lib = _load()
_P = ctypes.POINTER
_u8p = _P(ctypes.c_uint8)
_c = ctypes.c_char_p
_signatures = {
    "weld_version": (_c, []),
    "weld_error_name": (_c, [ctypes.c_int]),
    "weld_cancel_create": (ctypes.c_void_p, []),
    "weld_cancel_request": (None, [ctypes.c_void_p]),
    "weld_cancel_destroy": (None, [ctypes.c_void_p]),
    "weld_free": (None, [ctypes.c_void_p]),
    "weld_inspect": (ctypes.c_int, [ctypes.c_void_p, ctypes.c_size_t, _P(_PatchInfo), _P(_Error)]),
    "weld_verify": (ctypes.c_int, [ctypes.c_void_p, ctypes.c_size_t, _P(_ApplyOptions), _P(_PatchInfo), _P(_Error)]),
    "weld_apply": (ctypes.c_int, [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
                                  ctypes.c_size_t, _P(_ApplyOptions), _P(_Error)]),
    "weld_apply_size": (ctypes.c_int, [ctypes.c_void_p, ctypes.c_size_t, _P(_ApplyOptions), _P(ctypes.c_uint64),
                                       _P(_Error)]),
    "weld_diff_buffer": (ctypes.c_int, [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, _P(_u8p),
                                        _P(ctypes.c_size_t), _P(_DiffOptions), _P(_Error)]),
    "weld_inspect_file": (ctypes.c_int, [_c, _P(_PatchInfo), _P(_Error)]),
    "weld_verify_file": (ctypes.c_int, [_c, _c, _P(_ApplyOptions), _P(_PatchInfo), _P(_Error)]),
    "weld_apply_file": (ctypes.c_int, [_c, _c, _c, _P(_ApplyOptions), _P(_FileOptions), _P(_Error)]),
    "weld_apply_in_place": (ctypes.c_int, [_c, _c, _P(_ApplyOptions), _P(_InPlaceOptions), _P(_Error)]),
    "weld_diff_file": (ctypes.c_int, [_c, _c, _c, _P(_DiffOptions), _P(_FileOptions), _P(_Error)]),
    "weld_diff_tree": (ctypes.c_int, [_c, _c, _c, _P(_DiffOptions), _P(_TreeOptions), _P(_Error)]),
    "weld_apply_tree": (ctypes.c_int, [_c, _c, _P(_ApplyOptions), _P(_TreeOptions), _P(_Error)]),
    "weld_rollback_tree": (ctypes.c_int, [_c, _P(_TreeOptions), _P(_Error)]),
    "weld_inspect_tree": (ctypes.c_int, [_c, _P(_TreeInfo), _P(_PatchInfo), _P(_Error)]),
    "weld_verify_tree": (ctypes.c_int, [_c, _c, _P(_ApplyOptions), _P(_TreeInfo), _P(_PatchInfo), _P(_Error)]),
}
for _name, (_restype, _argtypes) in _signatures.items():
    _function = getattr(_lib, _name)
    _function.restype = _restype
    _function.argtypes = _argtypes


class Cancel:
    """Stops the calls given it, from any thread. Once requested, it stays requested."""

    def __init__(self) -> None:
        self._handle = _lib.weld_cancel_create()
        if not self._handle:
            raise MemoryError()

    def request(self) -> None:
        _lib.weld_cancel_request(self._handle)

    def __del__(self) -> None:
        handle = getattr(self, "_handle", None)
        if handle:
            _lib.weld_cancel_destroy(handle)
            self._handle = None


ProgressCallback = Callable[[Progress], Optional[bool]]


class _Call:
    """Holds what a call's options point to until the call returns: the callback, its errors, the cancel."""

    def __init__(self, progress: Optional[ProgressCallback], cancel: Optional[Cancel]):
        self.cancel = cancel
        self.raised: Optional[BaseException] = None
        self.function = None
        if progress is not None:
            lock = threading.Lock()

            def report(_context, reported):
                value = reported.contents
                try:
                    with lock:
                        return 1 if progress(Progress(_phase(value.phase), value.done, value.total)) else 0
                except BaseException as error:  # noqa: BLE001 - kept and raised once the call returns
                    self.raised = error
                    return 1

            self.function = _ProgressFn(report)

    def fill(self, options) -> None:
        if self.function is not None:
            options.progress = self.function
        if self.cancel is not None:
            options.cancel = self.cancel._handle

    def check(self, status: int, error: _Error) -> None:
        if self.raised is not None:
            raise self.raised
        _check(status, error)


def _check(status: int, error: _Error) -> None:
    if status != 0:
        raise WeldError(status, error.offset, error.detail.decode("utf-8", "replace"))


class _Bytes:
    """A pointer to a buffer's bytes that stays valid while this object lives."""

    def __init__(self, data: Buffer):
        if isinstance(data, bytes):
            self.keep = data
            self.size = len(data)
            self.pointer = ctypes.cast(ctypes.c_char_p(data), ctypes.c_void_p) if data else None
            return
        view = memoryview(data).cast("B")
        if view.readonly:
            self.keep = bytes(view)
            self.size = len(self.keep)
            self.pointer = ctypes.cast(ctypes.c_char_p(self.keep), ctypes.c_void_p) if self.keep else None
            return
        self.keep = view
        self.size = view.nbytes
        self.pointer = ctypes.addressof(ctypes.c_char.from_buffer(view)) if self.size else None


def _path(path: PathLike) -> bytes:
    return os.fsencode(os.fspath(path)) if sys.platform != "win32" else os.fspath(path).encode("utf-8")


_PROFILES = {"balanced": 0, "fast": 1, "max": 2}
_CODECS = {"zstd": 1, "lzma2": 2, "lz4": 3, "raw": 4}


def _options(kind):
    """Zero-filled options, each field's default, with their size set."""
    return kind(size=ctypes.sizeof(kind))


def _diff_options(call: _Call, profile: str, level: int, codec: Optional[str], threads: int, memory_budget: int,
                  executable_aware: bool, transform_streams: bool) -> _DiffOptions:
    options = _options(_DiffOptions)
    options.profile = _PROFILES[profile]
    options.level = level
    if codec is not None:
        options.codec = _CODECS[codec]
    options.threads = threads
    options.memory_budget = memory_budget
    options.no_executable_aware = int(not executable_aware)
    options.no_transform_streams = int(not transform_streams)
    call.fill(options)
    return options


def _apply_options(call: _Call, threads: int, memory_limit: int, verify_old: bool) -> _ApplyOptions:
    options = _options(_ApplyOptions)
    options.threads = threads
    options.memory_limit = memory_limit
    options.no_verify_old = int(not verify_old)
    call.fill(options)
    return options


def _info(raw: _PatchInfo) -> PatchInfo:
    return PatchInfo(raw.version, raw.old_size, raw.new_size, bytes(raw.old_hash), bytes(raw.new_hash), raw.hash_size,
                     raw.chunks, raw.memory, bool(raw.executable_aware), raw.executable_format, raw.instruction_set,
                     raw.executable_elements, raw.map_blocks, raw.changed_fields, raw.executable_rules,
                     raw.compressed_streams)


def _tree_info(raw: _TreeInfo, patch: _PatchInfo) -> TreeInfo:
    return TreeInfo(raw.files, raw.folders, raw.links, raw.kept, raw.copied, raw.rebuilt, raw.removed, raw.read,
                    _info(patch))


def version() -> str:
    return _lib.weld_version().decode()


def diff(old: Buffer, new: Buffer, *, profile: str = "balanced", level: int = 0, codec: Optional[str] = None,
         threads: int = 0, memory_budget: int = 0, executable_aware: bool = True, transform_streams: bool = True,
         progress: Optional[ProgressCallback] = None, cancel: Optional[Cancel] = None) -> bytes:
    """A patch that turns old into new. A progress callback that returns True stops the call."""
    call = _Call(progress, cancel)
    options = _diff_options(call, profile, level, codec, threads, memory_budget, executable_aware, transform_streams)
    old_bytes, new_bytes = _Bytes(old), _Bytes(new)
    patch = _u8p()
    size = ctypes.c_size_t()
    error = _Error()
    status = _lib.weld_diff_buffer(old_bytes.pointer, old_bytes.size, new_bytes.pointer, new_bytes.size,
                                   ctypes.byref(patch), ctypes.byref(size), ctypes.byref(options), ctypes.byref(error))
    try:
        call.check(status, error)
        return ctypes.string_at(patch, size.value)
    finally:
        _lib.weld_free(patch)


def inspect(patch: Buffer) -> PatchInfo:
    data = _Bytes(patch)
    info = _PatchInfo(size=ctypes.sizeof(_PatchInfo))
    error = _Error()
    _check(_lib.weld_inspect(data.pointer, data.size, ctypes.byref(info), ctypes.byref(error)), error)
    return _info(info)


def verify(patch: Buffer, *, memory_limit: int = 0) -> PatchInfo:
    """Checks what of the patch does not need the old file."""
    call = _Call(None, None)
    options = _apply_options(call, 0, memory_limit, True)
    data = _Bytes(patch)
    info = _PatchInfo(size=ctypes.sizeof(_PatchInfo))
    error = _Error()
    call.check(_lib.weld_verify(data.pointer, data.size, ctypes.byref(options), ctypes.byref(info),
                                ctypes.byref(error)), error)
    return _info(info)


def apply_into(old: Buffer, patch: Buffer, out: Buffer, *, threads: int = 0, memory_limit: int = 0,
               verify_old: bool = True, progress: Optional[ProgressCallback] = None,
               cancel: Optional[Cancel] = None) -> None:
    """Rebuilds the new file into out, a writable buffer of exactly its size."""
    call = _Call(progress, cancel)
    options = _apply_options(call, threads, memory_limit, verify_old)
    old_bytes, patch_bytes, out_bytes = _Bytes(old), _Bytes(patch), _Bytes(out)
    if isinstance(out_bytes.keep, bytes) and out_bytes.size:
        raise TypeError("out must be a writable buffer")
    error = _Error()
    call.check(_lib.weld_apply(old_bytes.pointer, old_bytes.size, patch_bytes.pointer, patch_bytes.size,
                               out_bytes.pointer, out_bytes.size, ctypes.byref(options), ctypes.byref(error)), error)


def apply(old: Buffer, patch: Buffer, **options) -> bytearray:
    """The new file that the patch makes from old."""
    call = _Call(None, None)
    limits = _apply_options(call, 0, options.get("memory_limit", 0), True)
    data = _Bytes(patch)
    size = ctypes.c_uint64()
    error = _Error()
    call.check(_lib.weld_apply_size(data.pointer, data.size, ctypes.byref(limits), ctypes.byref(size),
                                    ctypes.byref(error)), error)
    out = bytearray(size.value)
    apply_into(old, patch, out, **options)
    return out


def _file_options(overwrite: bool, flush: bool) -> _FileOptions:
    options = _options(_FileOptions)
    options.overwrite = int(overwrite)
    options.flush = int(flush)
    return options


def _tree_options(backup: bool = False, flush: bool = False, times: bool = False,
                  overwrite: bool = False) -> _TreeOptions:
    options = _options(_TreeOptions)
    options.backup, options.flush, options.times, options.overwrite = int(backup), int(flush), int(times), int(overwrite)
    return options


def diff_file(old: PathLike, new: PathLike, patch: PathLike, *, overwrite: bool = False, flush: bool = False,
              profile: str = "balanced", level: int = 0, codec: Optional[str] = None, threads: int = 0,
              memory_budget: int = 0, progress: Optional[ProgressCallback] = None,
              cancel: Optional[Cancel] = None) -> None:
    call = _Call(progress, cancel)
    options = _diff_options(call, profile, level, codec, threads, memory_budget, True, True)
    files = _file_options(overwrite, flush)
    error = _Error()
    call.check(_lib.weld_diff_file(_path(old), _path(new), _path(patch), ctypes.byref(options), ctypes.byref(files),
                                   ctypes.byref(error)), error)


def apply_file(old: PathLike, patch: PathLike, new: PathLike, *, overwrite: bool = False, flush: bool = False,
               threads: int = 0, memory_limit: int = 0, progress: Optional[ProgressCallback] = None,
               cancel: Optional[Cancel] = None) -> None:
    call = _Call(progress, cancel)
    options = _apply_options(call, threads, memory_limit, True)
    files = _file_options(overwrite, flush)
    error = _Error()
    call.check(_lib.weld_apply_file(_path(old), _path(patch), _path(new), ctypes.byref(options), ctypes.byref(files),
                                    ctypes.byref(error)), error)


def apply_in_place(file: PathLike, patch: PathLike, *, scratch_limit: int = 0, flush: bool = False,
                   threads: int = 0, progress: Optional[ProgressCallback] = None,
                   cancel: Optional[Cancel] = None) -> None:
    call = _Call(progress, cancel)
    options = _apply_options(call, threads, 0, True)
    in_place = _options(_InPlaceOptions)
    in_place.scratch_limit = scratch_limit
    in_place.flush = int(flush)
    error = _Error()
    call.check(_lib.weld_apply_in_place(_path(file), _path(patch), ctypes.byref(options), ctypes.byref(in_place),
                                        ctypes.byref(error)), error)


def inspect_file(patch: PathLike) -> PatchInfo:
    info = _PatchInfo(size=ctypes.sizeof(_PatchInfo))
    error = _Error()
    _check(_lib.weld_inspect_file(_path(patch), ctypes.byref(info), ctypes.byref(error)), error)
    return _info(info)


def verify_file(patch: PathLike, old: Optional[PathLike] = None, *, threads: int = 0) -> PatchInfo:
    call = _Call(None, None)
    options = _apply_options(call, threads, 0, True)
    info = _PatchInfo(size=ctypes.sizeof(_PatchInfo))
    error = _Error()
    call.check(_lib.weld_verify_file(_path(patch), None if old is None else _path(old), ctypes.byref(options),
                                     ctypes.byref(info), ctypes.byref(error)), error)
    return _info(info)


def diff_tree(old: PathLike, new: PathLike, patch: PathLike, *, overwrite: bool = False, times: bool = False,
              threads: int = 0, progress: Optional[ProgressCallback] = None, cancel: Optional[Cancel] = None) -> None:
    call = _Call(progress, cancel)
    options = _diff_options(call, "balanced", 0, None, threads, 0, True, True)
    trees = _tree_options(times=times, overwrite=overwrite)
    error = _Error()
    call.check(_lib.weld_diff_tree(_path(old), _path(new), _path(patch), ctypes.byref(options), ctypes.byref(trees),
                                   ctypes.byref(error)), error)


def apply_tree(tree: PathLike, patch: PathLike, *, backup: bool = False, flush: bool = False, threads: int = 0,
               progress: Optional[ProgressCallback] = None, cancel: Optional[Cancel] = None) -> None:
    call = _Call(progress, cancel)
    options = _apply_options(call, threads, 0, True)
    trees = _tree_options(backup=backup, flush=flush)
    error = _Error()
    call.check(_lib.weld_apply_tree(_path(tree), _path(patch), ctypes.byref(options), ctypes.byref(trees),
                                    ctypes.byref(error)), error)


def rollback_tree(tree: PathLike, *, flush: bool = False) -> None:
    trees = _tree_options(flush=flush)
    error = _Error()
    _check(_lib.weld_rollback_tree(_path(tree), ctypes.byref(trees), ctypes.byref(error)), error)


def inspect_tree(patch: PathLike) -> TreeInfo:
    info = _TreeInfo(size=ctypes.sizeof(_TreeInfo))
    inner = _PatchInfo(size=ctypes.sizeof(_PatchInfo))
    error = _Error()
    _check(_lib.weld_inspect_tree(_path(patch), ctypes.byref(info), ctypes.byref(inner), ctypes.byref(error)), error)
    return _tree_info(info, inner)


def verify_tree(patch: PathLike, old: Optional[PathLike] = None, *, threads: int = 0) -> TreeInfo:
    call = _Call(None, None)
    options = _apply_options(call, threads, 0, True)
    info = _TreeInfo(size=ctypes.sizeof(_TreeInfo))
    inner = _PatchInfo(size=ctypes.sizeof(_PatchInfo))
    error = _Error()
    call.check(_lib.weld_verify_tree(_path(patch), None if old is None else _path(old), ctypes.byref(options),
                                     ctypes.byref(info), ctypes.byref(inner), ctypes.byref(error)), error)
    return _tree_info(info, inner)
