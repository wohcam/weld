use std::fs;
use std::path::PathBuf;
use std::sync::Mutex;

fn sample(size: usize, seed: u32) -> Vec<u8> {
    let mut state = seed.wrapping_mul(2_654_435_761).wrapping_add(1);
    (0..size)
        .map(|_| {
            state = state.wrapping_mul(1_103_515_245).wrapping_add(12_345);
            ((state >> 16) % 64) as u8
        })
        .collect()
}

fn edited(data: &[u8], seed: u32) -> Vec<u8> {
    let mut out = data.to_vec();
    let mut state = seed;
    for _ in 0..20 {
        state = state.wrapping_mul(1_103_515_245).wrapping_add(12_345);
        let at = (state as usize >> 4) % out.len();
        out.splice(
            at..at + 1,
            std::iter::repeat((state >> 8) as u8).take(1 + (state as usize % 30)),
        );
    }
    out
}

struct Folder(PathBuf);

impl Folder {
    fn new(name: &str) -> Self {
        let path = std::env::temp_dir().join(format!("weld-rust-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&path);
        fs::create_dir_all(&path).unwrap();
        Self(path)
    }
}

impl Drop for Folder {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

#[test]
fn round_trip() {
    let old = sample(400_000, 1);
    let new = edited(&old, 2);
    let patch = weld::diff(&old, &new, &weld::DiffOptions::default()).unwrap();
    assert!(patch.len() < new.len() / 10);
    assert_eq!(
        weld::apply(&old, &patch, &weld::ApplyOptions::default()).unwrap(),
        new
    );
    let info = weld::inspect(&patch).unwrap();
    assert_eq!(
        (info.old_size, info.new_size),
        (old.len() as u64, new.len() as u64)
    );
    assert_eq!(weld::verify(&patch).unwrap(), info);
    let single = weld::DiffOptions {
        threads: 1,
        ..Default::default()
    };
    assert_eq!(weld::diff(&old, &new, &single).unwrap(), patch);
    let mut out = vec![0u8; new.len()];
    weld::apply_into(
        &old,
        &patch,
        &mut out,
        &weld::ApplyOptions {
            threads: 2,
            ..Default::default()
        },
    )
    .unwrap();
    assert_eq!(out, new);
    assert!(!weld::version().is_empty());
}

#[test]
fn errors() {
    let error = weld::inspect(b"not a patch at all").unwrap_err();
    assert_eq!(error.code, weld::ErrorCode::InvalidPatch);
    let old = sample(100_000, 3);
    let patch = weld::diff(&old, &edited(&old, 4), &weld::DiffOptions::default()).unwrap();
    let mut wrong = old.clone();
    wrong[7] ^= 1;
    let error = weld::apply(&wrong, &patch, &weld::ApplyOptions::default()).unwrap_err();
    assert_eq!(error.code, weld::ErrorCode::OldMismatch);
    assert!(!error.detail.is_empty());
    let limited = weld::ApplyOptions {
        memory_limit: weld::inspect(&patch).unwrap().new_size - 1,
        ..Default::default()
    };
    let error = weld::apply(&old, &patch, &limited).unwrap_err();
    assert_eq!(error.code, weld::ErrorCode::Limits);
}

#[test]
fn progress_and_cancel() {
    let old = sample(400_000, 5);
    let new = edited(&old, 6);
    let seen = Mutex::new(Vec::new());
    let record = |progress: weld::Progress| {
        seen.lock().unwrap().push(progress);
        false
    };
    weld::diff(
        &old,
        &new,
        &weld::DiffOptions {
            progress: Some(&record),
            ..Default::default()
        },
    )
    .unwrap();
    let seen = seen.into_inner().unwrap();
    assert_eq!(seen.first().unwrap().phase, weld::Phase::Search);
    assert_eq!(seen.last().unwrap().phase, weld::Phase::Check);
    assert_eq!(seen.last().unwrap().done, new.len() as u64);

    let stop = |_: weld::Progress| true;
    let error = weld::diff(
        &old,
        &new,
        &weld::DiffOptions {
            progress: Some(&stop),
            ..Default::default()
        },
    )
    .unwrap_err();
    assert_eq!(error.code, weld::ErrorCode::Cancelled);

    let cancel = weld::Cancel::new();
    std::thread::scope(|scope| {
        scope.spawn(|| cancel.request());
    });
    let patch = weld::diff(&old, &new, &weld::DiffOptions::default()).unwrap();
    let error = weld::apply(
        &old,
        &patch,
        &weld::ApplyOptions {
            cancel: Some(&cancel),
            ..Default::default()
        },
    )
    .unwrap_err();
    assert_eq!(error.code, weld::ErrorCode::Cancelled);
}

#[test]
fn files_and_trees() {
    let folder = Folder::new("files");
    let root = &folder.0;
    let (old, new) = (sample(100_000, 7), edited(&sample(100_000, 7), 8));
    fs::write(root.join("old"), &old).unwrap();
    fs::write(root.join("new"), &new).unwrap();
    let options = weld::DiffOptions::default();
    weld::diff_file(
        &root.join("old"),
        &root.join("new"),
        &root.join("patch"),
        false,
        &options,
    )
    .unwrap();
    let error = weld::diff_file(
        &root.join("old"),
        &root.join("new"),
        &root.join("patch"),
        false,
        &options,
    )
    .unwrap_err();
    assert_eq!(error.code, weld::ErrorCode::Exists);
    assert_eq!(
        weld::inspect_file(&root.join("patch")).unwrap().new_size,
        new.len() as u64
    );
    weld::verify_file(&root.join("patch"), Some(&root.join("old"))).unwrap();
    let apply = weld::ApplyOptions::default();
    weld::apply_file(
        &root.join("old"),
        &root.join("patch"),
        &root.join("rebuilt"),
        false,
        &apply,
    )
    .unwrap();
    assert_eq!(fs::read(root.join("rebuilt")).unwrap(), new);
    weld::apply_in_place(&root.join("old"), &root.join("patch"), &apply).unwrap();
    assert_eq!(fs::read(root.join("old")).unwrap(), new);

    let (a, b) = (sample(50_000, 9), sample(30_000, 10));
    for tree in ["old-tree", "work"] {
        fs::create_dir_all(root.join(tree).join("sub")).unwrap();
        fs::write(root.join(tree).join("a.bin"), &a).unwrap();
        fs::write(root.join(tree).join("sub").join("b.bin"), &b).unwrap();
    }
    fs::create_dir_all(root.join("new-tree").join("moved")).unwrap();
    fs::write(root.join("new-tree").join("a.bin"), edited(&a, 11)).unwrap();
    fs::write(root.join("new-tree").join("moved").join("b.bin"), &b).unwrap();
    let trees = weld::TreeOptions::default();
    weld::diff_tree(
        &root.join("old-tree"),
        &root.join("new-tree"),
        &root.join("tree.weld"),
        &trees,
        &options,
    )
    .unwrap();
    let info = weld::inspect_tree(&root.join("tree.weld")).unwrap();
    assert_eq!((info.files, info.copied), (2, 1));
    weld::verify_tree(&root.join("tree.weld"), Some(&root.join("work"))).unwrap();
    let backup = weld::TreeOptions {
        backup: true,
        ..Default::default()
    };
    weld::apply_tree(&root.join("work"), &root.join("tree.weld"), &backup, &apply).unwrap();
    assert_eq!(
        fs::read(root.join("work").join("moved").join("b.bin")).unwrap(),
        b
    );
    weld::rollback_tree(&root.join("work")).unwrap();
    assert_eq!(
        fs::read(root.join("work").join("sub").join("b.bin")).unwrap(),
        b
    );
}
