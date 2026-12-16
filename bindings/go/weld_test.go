package weld_test

import (
	"bytes"
	"context"
	"errors"
	"math/rand"
	"os"
	"path/filepath"
	"testing"

	weld "github.com/wohcam/weld/bindings/go"
)

func sample(size int, seed int64) []byte {
	random := rand.New(rand.NewSource(seed))
	out := make([]byte, size)
	for i := range out {
		out[i] = byte(random.Intn(64))
	}
	return out
}

func edited(data []byte, seed int64) []byte {
	random := rand.New(rand.NewSource(seed))
	out := append([]byte(nil), data...)
	for i := 0; i < 20; i++ {
		at := random.Intn(len(out))
		run := bytes.Repeat([]byte{byte(random.Intn(256))}, 1+random.Intn(30))
		out = append(out[:at], append(run, out[at+1:]...)...)
	}
	return out
}

func code(err error) weld.ErrorCode {
	var failed *weld.Error
	if errors.As(err, &failed) {
		return failed.Code
	}
	return 0
}

func TestRoundTrip(t *testing.T) {
	old := sample(400_000, 1)
	next := edited(old, 2)
	ctx := context.Background()
	patch, err := weld.Diff(ctx, old, next, nil)
	if err != nil || len(patch) >= len(next)/10 {
		t.Fatalf("diff: %v, %d bytes", err, len(patch))
	}
	rebuilt, err := weld.Apply(ctx, old, patch, nil)
	if err != nil || !bytes.Equal(rebuilt, next) {
		t.Fatalf("apply: %v", err)
	}
	info, err := weld.Inspect(patch)
	if err != nil || info.OldSize != uint64(len(old)) || info.NewSize != uint64(len(next)) {
		t.Fatalf("inspect: %v %+v", err, info)
	}
	if verified, err := weld.Verify(patch); err != nil || verified != info {
		t.Fatalf("verify: %v", err)
	}
	single := weld.DiffOptions{Threads: 1}
	if again, err := weld.Diff(ctx, old, next, &single); err != nil || !bytes.Equal(again, patch) {
		t.Fatalf("diff on one thread: %v", err)
	}
	out := make([]byte, len(next))
	if err := weld.ApplyInto(ctx, old, patch, out, &weld.ApplyOptions{Threads: 2}); err != nil || !bytes.Equal(out, next) {
		t.Fatalf("apply into: %v", err)
	}
	if weld.Version() == "" {
		t.Fatal("no version")
	}
}

func TestErrors(t *testing.T) {
	if _, err := weld.Inspect([]byte("not a patch at all")); code(err) != weld.InvalidPatch {
		t.Fatalf("inspect: %v", err)
	}
	old := sample(100_000, 3)
	patch, _ := weld.Diff(nil, old, edited(old, 4), nil)
	wrong := append([]byte(nil), old...)
	wrong[3] ^= 1
	if _, err := weld.Apply(nil, wrong, patch, nil); code(err) != weld.OldMismatch {
		t.Fatalf("apply: %v", err)
	}
	info, _ := weld.Inspect(patch)
	limited := &weld.ApplyOptions{MemoryLimit: info.NewSize - 1}
	if _, err := weld.Apply(nil, old, patch, limited); code(err) != weld.Limits {
		t.Fatalf("apply over the limit: %v", err)
	}
}

func TestProgressAndCancel(t *testing.T) {
	old := sample(400_000, 5)
	next := edited(old, 6)
	var seen []weld.Progress
	var options weld.DiffOptions
	options.Progress = func(p weld.Progress) bool {
		seen = append(seen, p)
		return false
	}
	if _, err := weld.Diff(context.Background(), old, next, &options); err != nil {
		t.Fatal(err)
	}
	if seen[0].Phase != weld.Search || seen[len(seen)-1].Phase != weld.Check || seen[len(seen)-1].Done != uint64(len(next)) {
		t.Fatalf("progress: %+v", seen)
	}
	options.Progress = func(weld.Progress) bool { return true }
	if _, err := weld.Diff(context.Background(), old, next, &options); code(err) != weld.Cancelled {
		t.Fatalf("progress stop: %v", err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	if _, err := weld.Diff(ctx, old, next, nil); code(err) != weld.Cancelled {
		t.Fatalf("cancelled context: %v", err)
	}
}

func TestFilesAndTrees(t *testing.T) {
	root := t.TempDir()
	at := func(parts ...string) string { return filepath.Join(append([]string{root}, parts...)...) }
	write := func(path string, data []byte) {
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, data, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	read := func(path string) []byte {
		data, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		return data
	}
	ctx := context.Background()
	old, next := sample(100_000, 7), edited(sample(100_000, 7), 8)
	write(at("old"), old)
	write(at("new"), next)
	if err := weld.DiffFile(ctx, at("old"), at("new"), at("patch"), false, nil); err != nil {
		t.Fatal(err)
	}
	if err := weld.DiffFile(ctx, at("old"), at("new"), at("patch"), false, nil); code(err) != weld.Exists {
		t.Fatalf("second diff: %v", err)
	}
	if info, err := weld.InspectFile(at("patch")); err != nil || info.NewSize != uint64(len(next)) {
		t.Fatalf("inspect file: %v", err)
	}
	if _, err := weld.VerifyFile(at("patch"), at("old")); err != nil {
		t.Fatal(err)
	}
	if err := weld.ApplyFile(ctx, at("old"), at("patch"), at("rebuilt"), false, nil); err != nil || !bytes.Equal(read(at("rebuilt")), next) {
		t.Fatalf("apply file: %v", err)
	}
	if err := weld.ApplyInPlace(ctx, at("old"), at("patch"), nil); err != nil || !bytes.Equal(read(at("old")), next) {
		t.Fatalf("apply in place: %v", err)
	}

	a, b := sample(50_000, 9), sample(30_000, 10)
	for _, tree := range []string{"old-tree", "work"} {
		write(at(tree, "a.bin"), a)
		write(at(tree, "sub", "b.bin"), b)
	}
	write(at("new-tree", "a.bin"), edited(a, 11))
	write(at("new-tree", "moved", "b.bin"), b)
	if err := weld.DiffTree(ctx, at("old-tree"), at("new-tree"), at("tree.weld"), false, nil); err != nil {
		t.Fatal(err)
	}
	if info, err := weld.InspectTree(at("tree.weld")); err != nil || info.Files != 2 || info.Copied != 1 {
		t.Fatalf("inspect tree: %v %+v", err, info)
	}
	if _, err := weld.VerifyTree(at("tree.weld"), at("work")); err != nil {
		t.Fatal(err)
	}
	if err := weld.ApplyTree(ctx, at("work"), at("tree.weld"), true, nil); err != nil || !bytes.Equal(read(at("work", "moved", "b.bin")), b) {
		t.Fatalf("apply tree: %v", err)
	}
	if err := weld.RollbackTree(at("work")); err != nil || !bytes.Equal(read(at("work", "sub", "b.bin")), b) {
		t.Fatalf("rollback: %v", err)
	}
}
