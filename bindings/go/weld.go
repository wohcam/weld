// Package weld is binary diff and patch through the C interface of the weld shared library.
//
// Build it with CGO_CFLAGS=-I<include folder of a weld build or install>, which holds the generated weld/version.h,
// and CGO_LDFLAGS=-L<folder of libweld> when the library is not where the linker looks. Calls take a
// context whose cancellation stops them, and a progress callback that runs on weld's threads, never twice at once
// for one call; returning true from it stops the call too.
package weld

/*
#cgo CFLAGS: -I${SRCDIR}/../../include
#cgo !windows LDFLAGS: -lweld
#cgo windows LDFLAGS: -lweld_shared
#include <stdint.h>
#include <stdlib.h>
#include <weld/c.h>

weld_progress_fn weld_go_progress(void);
void *weld_go_context(uintptr_t handle);
*/
import "C"

import (
	"bytes"
	"context"
	"fmt"
	"math"
	"runtime/cgo"
	"sync"
	"unsafe"
)

type ErrorCode int

const (
	InvalidPatch ErrorCode = iota + 1
	Unsupported
	Limits
	OldMismatch
	NewMismatch
	Io
	Exists
	Cancelled
	OutOfMemory
	InvalidArgument
	Busy
	Internal
)

// Error is a failed call: its code, the bytes of the patch read when it was found, and what went wrong.
type Error struct {
	Code   ErrorCode
	Offset uint64
	Detail string
}

func (e *Error) Error() string {
	return fmt.Sprintf("%s: %s", C.GoString(C.weld_error_name(C.int(e.Code))), e.Detail)
}

type Phase int

const (
	Search Phase = iota
	Encode
	Check
	Rebuild
	Write
	Scan
	Stage
	Commit
)

type Progress struct {
	Phase Phase
	Done  uint64
	Total uint64
}

// ProgressFunc returns true to stop the call.
type ProgressFunc func(Progress) bool

type Profile int

const (
	Balanced Profile = iota
	Fast
	Max
)

type Codec int

const (
	// DefaultCodec is LZMA2 for the max profile and zstd for the others.
	DefaultCodec Codec = iota
	Zstd
	Lzma2
	Lz4
	Raw
)

// DiffOptions' zero value is the defaults.
type DiffOptions struct {
	Profile Profile
	// 1 to 22, or 0 for the profile's.
	Level int
	Codec Codec
	// 0 uses every core.
	Threads      int
	MemoryBudget uint64
	GeneralOnly  bool
	KeepStreams  bool
	Progress     ProgressFunc
}

type ApplyOptions struct {
	// 0 uses every core.
	Threads int
	// Heap bytes apply may allocate, or 0 for a safe share of physical memory.
	MemoryLimit  uint64
	SkipOldCheck bool
	Progress     ProgressFunc
}

type PatchInfo struct {
	Version            uint32
	OldSize            uint64
	NewSize            uint64
	OldHash            [32]byte
	NewHash            [32]byte
	HashSize           uint32
	Chunks             uint64
	Memory             uint64
	ExecutableAware    bool
	ExecutableFormat   int
	InstructionSet     int
	ExecutableElements uint64
	MapBlocks          uint64
	ChangedFields      uint64
	ExecutableRules    uint64
	CompressedStreams  uint64
}

type TreeInfo struct {
	Files, Folders, Links, Kept, Copied, Rebuilt, Removed, Read uint64
	Patch                                                       PatchInfo
}

type progressState struct {
	callback ProgressFunc
	lock     sync.Mutex
	panicked any
}

//export weldGoProgress
func weldGoProgress(context C.uintptr_t, progress *C.weld_progress) C.int {
	state := cgo.Handle(context).Value().(*progressState)
	state.lock.Lock()
	defer state.lock.Unlock()
	stop := true
	func() {
		defer func() {
			if r := recover(); r != nil {
				state.panicked = r
			}
		}()
		stop = state.callback(Progress{Phase(progress.phase), uint64(progress.done), uint64(progress.total)})
	}()
	if stop {
		return 1
	}
	return 0
}

// call holds what a call's options point to while it runs.
type call struct {
	handle   cgo.Handle
	state    *progressState
	cancel   *C.weld_cancel
	done     chan struct{}
	finished sync.WaitGroup
}

func begin(ctx context.Context, progress ProgressFunc) (*call, error) {
	c := &call{}
	if progress != nil {
		c.state = &progressState{callback: progress}
		c.handle = cgo.NewHandle(c.state)
	}
	if ctx != nil && ctx.Done() != nil {
		c.cancel = C.weld_cancel_create()
		if c.cancel == nil {
			c.end()
			return nil, &Error{Code: OutOfMemory, Detail: "out of memory"}
		}
		c.done = make(chan struct{})
		c.finished.Add(1)
		go func() {
			defer c.finished.Done()
			select {
			case <-ctx.Done():
				C.weld_cancel_request(c.cancel)
			case <-c.done:
			}
		}()
	}
	return c, nil
}

func (c *call) fillProgress(progress *C.weld_progress_fn, context *unsafe.Pointer, cancel **C.weld_cancel) {
	if c.state != nil {
		*progress = C.weld_go_progress()
		*context = C.weld_go_context(C.uintptr_t(c.handle))
	}
	*cancel = c.cancel
}

func (c *call) end() {
	if c.done != nil {
		close(c.done)
		c.finished.Wait()
	}
	if c.cancel != nil {
		C.weld_cancel_destroy(c.cancel)
	}
	if c.state != nil {
		c.handle.Delete()
	}
}

func (c *call) check(status C.int, err *C.weld_error) error {
	if c.state != nil && c.state.panicked != nil {
		panic(c.state.panicked)
	}
	return check(status, err)
}

func check(status C.int, err *C.weld_error) error {
	if status == 0 {
		return nil
	}
	return &Error{Code: ErrorCode(status), Offset: uint64(err.offset), Detail: C.GoString(&err.detail[0])}
}

func bytesOf(b []byte) *C.uint8_t {
	if len(b) == 0 {
		return nil
	}
	return (*C.uint8_t)(unsafe.Pointer(&b[0]))
}

func (c *call) diffOptions(o *DiffOptions) C.weld_diff_options {
	var raw C.weld_diff_options
	raw.size = C.size_t(unsafe.Sizeof(raw))
	var given DiffOptions
	if o != nil {
		given = *o
	}
	raw.profile = C.int(given.Profile)
	raw.level = C.int(given.Level)
	raw.codec = C.int(given.Codec)
	raw.threads = C.int(given.Threads)
	raw.memory_budget = C.uint64_t(given.MemoryBudget)
	raw.no_executable_aware = boolInt(given.GeneralOnly)
	raw.no_transform_streams = boolInt(given.KeepStreams)
	c.fillProgress(&raw.progress, &raw.progress_context, &raw.cancel)
	return raw
}

func (c *call) applyOptions(o *ApplyOptions) C.weld_apply_options {
	var raw C.weld_apply_options
	raw.size = C.size_t(unsafe.Sizeof(raw))
	if o != nil {
		raw.threads = C.int(o.Threads)
		raw.memory_limit = C.uint64_t(o.MemoryLimit)
		raw.no_verify_old = boolInt(o.SkipOldCheck)
	}
	c.fillProgress(&raw.progress, &raw.progress_context, &raw.cancel)
	return raw
}

func boolInt(b bool) C.int {
	if b {
		return 1
	}
	return 0
}

func progressOf(o *DiffOptions) ProgressFunc {
	if o == nil {
		return nil
	}
	return o.Progress
}

func applyProgressOf(o *ApplyOptions) ProgressFunc {
	if o == nil {
		return nil
	}
	return o.Progress
}

func patchInfo(raw *C.weld_patch_info) PatchInfo {
	info := PatchInfo{
		Version: uint32(raw.version), OldSize: uint64(raw.old_size), NewSize: uint64(raw.new_size),
		HashSize: uint32(raw.hash_size), Chunks: uint64(raw.chunks), Memory: uint64(raw.memory),
		ExecutableAware: raw.executable_aware != 0, ExecutableFormat: int(raw.executable_format),
		InstructionSet: int(raw.instruction_set), ExecutableElements: uint64(raw.executable_elements),
		MapBlocks: uint64(raw.map_blocks), ChangedFields: uint64(raw.changed_fields),
		ExecutableRules: uint64(raw.executable_rules), CompressedStreams: uint64(raw.compressed_streams),
	}
	for i := range info.OldHash {
		info.OldHash[i] = byte(raw.old_hash[i])
		info.NewHash[i] = byte(raw.new_hash[i])
	}
	return info
}

func treeInfo(raw *C.weld_tree_info, patch *C.weld_patch_info) TreeInfo {
	return TreeInfo{uint64(raw.files), uint64(raw.folders), uint64(raw.links), uint64(raw.kept), uint64(raw.copied),
		uint64(raw.rebuilt), uint64(raw.removed), uint64(raw.read), patchInfo(patch)}
}

// Version is the library's version.
func Version() string {
	return C.GoString(C.weld_version())
}

// Diff returns a patch that turns old into new.
func Diff(ctx context.Context, old, next []byte, options *DiffOptions) ([]byte, error) {
	c, err := begin(ctx, progressOf(options))
	if err != nil {
		return nil, err
	}
	defer c.end()
	raw := c.diffOptions(options)
	var patch *C.uint8_t
	var size C.size_t
	var cerr C.weld_error
	status := C.weld_diff_buffer(bytesOf(old), C.size_t(len(old)), bytesOf(next), C.size_t(len(next)), &patch, &size,
		&raw, &cerr)
	defer C.weld_free(unsafe.Pointer(patch))
	if err := c.check(status, &cerr); err != nil {
		return nil, err
	}
	return bytes.Clone(unsafe.Slice((*byte)(unsafe.Pointer(patch)), size)), nil
}

func Inspect(patch []byte) (PatchInfo, error) {
	var info C.weld_patch_info
	info.size = C.size_t(unsafe.Sizeof(info))
	var cerr C.weld_error
	if err := check(C.weld_inspect(bytesOf(patch), C.size_t(len(patch)), &info, &cerr), &cerr); err != nil {
		return PatchInfo{}, err
	}
	return patchInfo(&info), nil
}

// Verify checks what of the patch does not need the old file.
func Verify(patch []byte) (PatchInfo, error) {
	var info C.weld_patch_info
	info.size = C.size_t(unsafe.Sizeof(info))
	var cerr C.weld_error
	if err := check(C.weld_verify(bytesOf(patch), C.size_t(len(patch)), nil, &info, &cerr), &cerr); err != nil {
		return PatchInfo{}, err
	}
	return patchInfo(&info), nil
}

// ApplyInto rebuilds the new file into out, which must hold exactly its size.
func ApplyInto(ctx context.Context, old, patch, out []byte, options *ApplyOptions) error {
	c, err := begin(ctx, applyProgressOf(options))
	if err != nil {
		return err
	}
	defer c.end()
	raw := c.applyOptions(options)
	var cerr C.weld_error
	status := C.weld_apply(bytesOf(old), C.size_t(len(old)), bytesOf(patch), C.size_t(len(patch)), bytesOf(out),
		C.size_t(len(out)), &raw, &cerr)
	return c.check(status, &cerr)
}

// Apply returns the new file that patch makes from old.
func Apply(ctx context.Context, old, patch []byte, options *ApplyOptions) ([]byte, error) {
	var raw C.weld_apply_options
	raw.size = C.size_t(unsafe.Sizeof(raw))
	if options != nil {
		raw.memory_limit = C.uint64_t(options.MemoryLimit)
	}
	var size C.uint64_t
	var cerr C.weld_error
	if err := check(C.weld_apply_size(bytesOf(patch), C.size_t(len(patch)), &raw, &size, &cerr), &cerr); err != nil {
		return nil, err
	}
	if uint64(size) > uint64(math.MaxInt) {
		return nil, &Error{Code: Limits, Detail: "the new file does not fit in memory"}
	}
	out := make([]byte, int(size))
	if err := ApplyInto(ctx, old, patch, out, options); err != nil {
		return nil, err
	}
	return out, nil
}

type cString struct{ values []*C.char }

func (s *cString) of(text string) *C.char {
	value := C.CString(text)
	s.values = append(s.values, value)
	return value
}

func (s *cString) free() {
	for _, value := range s.values {
		C.free(unsafe.Pointer(value))
	}
}

func fileOptions(overwrite bool) C.weld_file_options {
	var raw C.weld_file_options
	raw.size = C.size_t(unsafe.Sizeof(raw))
	raw.overwrite = boolInt(overwrite)
	return raw
}

func treeOptions(backup, overwrite bool) C.weld_tree_options {
	var raw C.weld_tree_options
	raw.size = C.size_t(unsafe.Sizeof(raw))
	raw.backup = boolInt(backup)
	raw.overwrite = boolInt(overwrite)
	return raw
}

func DiffFile(ctx context.Context, old, next, patch string, overwrite bool, options *DiffOptions) error {
	c, err := begin(ctx, progressOf(options))
	if err != nil {
		return err
	}
	defer c.end()
	var s cString
	defer s.free()
	raw := c.diffOptions(options)
	files := fileOptions(overwrite)
	var cerr C.weld_error
	return c.check(C.weld_diff_file(s.of(old), s.of(next), s.of(patch), &raw, &files, &cerr), &cerr)
}

func ApplyFile(ctx context.Context, old, patch, next string, overwrite bool, options *ApplyOptions) error {
	c, err := begin(ctx, applyProgressOf(options))
	if err != nil {
		return err
	}
	defer c.end()
	var s cString
	defer s.free()
	raw := c.applyOptions(options)
	files := fileOptions(overwrite)
	var cerr C.weld_error
	return c.check(C.weld_apply_file(s.of(old), s.of(patch), s.of(next), &raw, &files, &cerr), &cerr)
}

// ApplyInPlace rebuilds the new file over file, journaled so that a call after a crash goes on.
func ApplyInPlace(ctx context.Context, file, patch string, options *ApplyOptions) error {
	c, err := begin(ctx, applyProgressOf(options))
	if err != nil {
		return err
	}
	defer c.end()
	var s cString
	defer s.free()
	raw := c.applyOptions(options)
	var cerr C.weld_error
	return c.check(C.weld_apply_in_place(s.of(file), s.of(patch), &raw, nil, &cerr), &cerr)
}

func InspectFile(patch string) (PatchInfo, error) {
	var s cString
	defer s.free()
	var info C.weld_patch_info
	info.size = C.size_t(unsafe.Sizeof(info))
	var cerr C.weld_error
	if err := check(C.weld_inspect_file(s.of(patch), &info, &cerr), &cerr); err != nil {
		return PatchInfo{}, err
	}
	return patchInfo(&info), nil
}

// VerifyFile also rebuilds the new file without keeping it when old is not empty.
func VerifyFile(patch, old string) (PatchInfo, error) {
	var s cString
	defer s.free()
	var oldPath *C.char
	if old != "" {
		oldPath = s.of(old)
	}
	var info C.weld_patch_info
	info.size = C.size_t(unsafe.Sizeof(info))
	var cerr C.weld_error
	if err := check(C.weld_verify_file(s.of(patch), oldPath, nil, &info, &cerr), &cerr); err != nil {
		return PatchInfo{}, err
	}
	return patchInfo(&info), nil
}

func DiffTree(ctx context.Context, old, next, patch string, overwrite bool, options *DiffOptions) error {
	c, err := begin(ctx, progressOf(options))
	if err != nil {
		return err
	}
	defer c.end()
	var s cString
	defer s.free()
	raw := c.diffOptions(options)
	trees := treeOptions(false, overwrite)
	var cerr C.weld_error
	return c.check(C.weld_diff_tree(s.of(old), s.of(next), s.of(patch), &raw, &trees, &cerr), &cerr)
}

func ApplyTree(ctx context.Context, tree, patch string, backup bool, options *ApplyOptions) error {
	c, err := begin(ctx, applyProgressOf(options))
	if err != nil {
		return err
	}
	defer c.end()
	var s cString
	defer s.free()
	raw := c.applyOptions(options)
	trees := treeOptions(backup, false)
	var cerr C.weld_error
	return c.check(C.weld_apply_tree(s.of(tree), s.of(patch), &raw, &trees, &cerr), &cerr)
}

func RollbackTree(tree string) error {
	var s cString
	defer s.free()
	var cerr C.weld_error
	return check(C.weld_rollback_tree(s.of(tree), nil, &cerr), &cerr)
}

func InspectTree(patch string) (TreeInfo, error) {
	var s cString
	defer s.free()
	var info C.weld_tree_info
	info.size = C.size_t(unsafe.Sizeof(info))
	var inner C.weld_patch_info
	inner.size = C.size_t(unsafe.Sizeof(inner))
	var cerr C.weld_error
	if err := check(C.weld_inspect_tree(s.of(patch), &info, &inner, &cerr), &cerr); err != nil {
		return TreeInfo{}, err
	}
	return treeInfo(&info, &inner), nil
}

// VerifyTree also rebuilds what ApplyTree would without writing it when old is not empty.
func VerifyTree(patch, old string) (TreeInfo, error) {
	var s cString
	defer s.free()
	var oldPath *C.char
	if old != "" {
		oldPath = s.of(old)
	}
	var info C.weld_tree_info
	info.size = C.size_t(unsafe.Sizeof(info))
	var inner C.weld_patch_info
	inner.size = C.size_t(unsafe.Sizeof(inner))
	var cerr C.weld_error
	if err := check(C.weld_verify_tree(s.of(patch), oldPath, nil, &info, &inner, &cerr), &cerr); err != nil {
		return TreeInfo{}, err
	}
	return treeInfo(&info, &inner), nil
}
