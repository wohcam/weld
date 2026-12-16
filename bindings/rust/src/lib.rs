//! Binary diff and patch through the C interface of the weld shared library.
//!
//! Inputs are borrowed slices, `apply_into` writes into a slice the caller owns, and every call may run on any
//! thread. A progress callback runs on weld's threads, never twice at once for one call; returning `true` from it
//! stops the call, as does a `Cancel` requested from any thread.

use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::fmt;
use std::path::Path;
use std::ptr;

mod sys {
    use std::ffi::{c_char, c_int, c_void};

    #[repr(C)]
    pub struct Error {
        pub code: c_int,
        pub system_error: u32,
        pub offset: u64,
        pub reserved: [u64; 4],
        pub detail: [c_char; 512],
    }

    #[repr(C)]
    pub struct Progress {
        pub phase: c_int,
        pub done: u64,
        pub total: u64,
    }

    pub type ProgressFn = Option<unsafe extern "C" fn(*mut c_void, *const Progress) -> c_int>;

    #[repr(C)]
    pub struct DiffOptions {
        pub size: usize,
        pub profile: c_int,
        pub level: c_int,
        pub window_log: c_int,
        pub codec: c_int,
        pub threads: c_int,
        pub no_executable_aware: c_int,
        pub no_transform_streams: c_int,
        pub reserved: c_int,
        pub progress: ProgressFn,
        pub progress_context: *mut c_void,
        pub cancel: *mut c_void,
        pub memory_budget: u64,
    }

    #[repr(C)]
    pub struct ApplyOptions {
        pub size: usize,
        pub no_verify_old: c_int,
        pub threads: c_int,
        pub progress: ProgressFn,
        pub progress_context: *mut c_void,
        pub cancel: *mut c_void,
        pub memory_limit: u64,
    }

    #[repr(C)]
    pub struct FileOptions {
        pub size: usize,
        pub overwrite: c_int,
        pub flush: c_int,
        pub no_map_old: c_int,
        pub resume: c_int,
    }

    #[repr(C)]
    pub struct InPlaceOptions {
        pub size: usize,
        pub journal: *const c_char,
        pub flush: c_int,
        pub reserved: c_int,
        pub scratch_limit: u64,
    }

    #[repr(C)]
    pub struct TreeOptions {
        pub size: usize,
        pub backup: c_int,
        pub flush: c_int,
        pub times: c_int,
        pub overwrite: c_int,
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct PatchInfo {
        pub size: usize,
        pub version: u32,
        pub hash_size: u32,
        pub old_size: u64,
        pub new_size: u64,
        pub old_hash: [u8; 32],
        pub new_hash: [u8; 32],
        pub chunks: u64,
        pub memory: u64,
        pub executable_aware: c_int,
        pub executable_format: c_int,
        pub instruction_set: c_int,
        pub executable_elements: u64,
        pub map_blocks: u64,
        pub changed_fields: u64,
        pub executable_rules: u64,
        pub compressed_streams: u64,
    }

    #[repr(C)]
    pub struct TreeInfo {
        pub size: usize,
        pub files: u64,
        pub folders: u64,
        pub links: u64,
        pub kept: u64,
        pub copied: u64,
        pub rebuilt: u64,
        pub removed: u64,
        pub read: u64,
    }

    extern "C" {
        pub fn weld_version() -> *const c_char;
        pub fn weld_cancel_create() -> *mut c_void;
        pub fn weld_cancel_request(cancel: *mut c_void);
        pub fn weld_cancel_destroy(cancel: *mut c_void);
        pub fn weld_free(buffer: *mut c_void);
        pub fn weld_inspect(
            patch: *const u8,
            size: usize,
            info: *mut PatchInfo,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_verify(
            patch: *const u8,
            size: usize,
            options: *const ApplyOptions,
            info: *mut PatchInfo,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_apply(
            old: *const u8,
            old_size: usize,
            patch: *const u8,
            patch_size: usize,
            out: *mut u8,
            out_size: usize,
            options: *const ApplyOptions,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_apply_size(
            patch: *const u8,
            patch_size: usize,
            options: *const ApplyOptions,
            new_size: *mut u64,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_diff_buffer(
            old: *const u8,
            old_size: usize,
            new: *const u8,
            new_size: usize,
            patch: *mut *mut u8,
            patch_size: *mut usize,
            options: *const DiffOptions,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_inspect_file(
            patch: *const c_char,
            info: *mut PatchInfo,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_verify_file(
            patch: *const c_char,
            old: *const c_char,
            options: *const ApplyOptions,
            info: *mut PatchInfo,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_apply_file(
            old: *const c_char,
            patch: *const c_char,
            new: *const c_char,
            options: *const ApplyOptions,
            file_options: *const FileOptions,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_apply_in_place(
            file: *const c_char,
            patch: *const c_char,
            options: *const ApplyOptions,
            in_place: *const InPlaceOptions,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_diff_file(
            old: *const c_char,
            new: *const c_char,
            patch: *const c_char,
            options: *const DiffOptions,
            file_options: *const FileOptions,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_diff_tree(
            old: *const c_char,
            new: *const c_char,
            patch: *const c_char,
            options: *const DiffOptions,
            tree_options: *const TreeOptions,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_apply_tree(
            tree: *const c_char,
            patch: *const c_char,
            options: *const ApplyOptions,
            tree_options: *const TreeOptions,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_rollback_tree(
            tree: *const c_char,
            tree_options: *const TreeOptions,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_inspect_tree(
            patch: *const c_char,
            info: *mut TreeInfo,
            patch_info: *mut PatchInfo,
            error: *mut Error,
        ) -> c_int;
        pub fn weld_verify_tree(
            patch: *const c_char,
            old: *const c_char,
            options: *const ApplyOptions,
            info: *mut TreeInfo,
            patch_info: *mut PatchInfo,
            error: *mut Error,
        ) -> c_int;
    }
}

/// Why a call failed, as the C interface's WELD_ERROR_ codes. A later library may add codes, which come as `Unknown`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[non_exhaustive]
pub enum ErrorCode {
    InvalidPatch,
    Unsupported,
    Limits,
    OldMismatch,
    NewMismatch,
    Io,
    Exists,
    Cancelled,
    OutOfMemory,
    InvalidArgument,
    Busy,
    Internal,
    Unknown(i32),
}

impl ErrorCode {
    fn from_raw(code: c_int) -> Self {
        match code {
            1 => Self::InvalidPatch,
            2 => Self::Unsupported,
            3 => Self::Limits,
            4 => Self::OldMismatch,
            5 => Self::NewMismatch,
            6 => Self::Io,
            7 => Self::Exists,
            8 => Self::Cancelled,
            9 => Self::OutOfMemory,
            10 => Self::InvalidArgument,
            11 => Self::Busy,
            12 => Self::Internal,
            other => Self::Unknown(other),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Error {
    pub code: ErrorCode,
    /// Bytes of the patch read when the error was found; 0 when the patch is not involved.
    pub offset: u64,
    pub detail: String,
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{:?}: {}", self.code, self.detail)
    }
}

impl std::error::Error for Error {}

pub type Result<T> = std::result::Result<T, Error>;

/// A later library may add phases, which come as `Unknown`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[non_exhaustive]
pub enum Phase {
    Search,
    Encode,
    Check,
    Rebuild,
    Write,
    Scan,
    Stage,
    Commit,
    Unknown(i32),
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Progress {
    pub phase: Phase,
    pub done: u64,
    pub total: u64,
}

/// Returns `true` to stop the call.
pub type ProgressCallback<'a> = &'a (dyn Fn(Progress) -> bool + Sync);

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[non_exhaustive]
pub enum Profile {
    Balanced = 0,
    Fast = 1,
    Max = 2,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[non_exhaustive]
pub enum Codec {
    Zstd = 1,
    Lzma2 = 2,
    Lz4 = 3,
    Raw = 4,
}

/// Stops the calls given it, from any thread. Once requested, it stays requested.
pub struct Cancel(*mut c_void);

// weld_cancel_request may be called from any thread.
unsafe impl Send for Cancel {}
unsafe impl Sync for Cancel {}

impl Cancel {
    pub fn new() -> Self {
        let handle = unsafe { sys::weld_cancel_create() };
        assert!(!handle.is_null(), "out of memory");
        Self(handle)
    }

    pub fn request(&self) {
        unsafe { sys::weld_cancel_request(self.0) }
    }
}

impl Default for Cancel {
    fn default() -> Self {
        Self::new()
    }
}

impl Drop for Cancel {
    fn drop(&mut self) {
        unsafe { sys::weld_cancel_destroy(self.0) }
    }
}

#[derive(Clone, Copy, Default)]
pub struct DiffOptions<'a> {
    pub profile: Option<Profile>,
    /// 1 to 22, or 0 for the profile's.
    pub level: i32,
    /// LZMA2 for `Profile::Max` and zstd for the others unless set.
    pub codec: Option<Codec>,
    /// 0 uses every core.
    pub threads: i32,
    pub memory_budget: u64,
    pub general_only: bool,
    pub keep_streams: bool,
    pub progress: Option<ProgressCallback<'a>>,
    pub cancel: Option<&'a Cancel>,
}

#[derive(Clone, Copy)]
pub struct ApplyOptions<'a> {
    /// 0 uses every core.
    pub threads: i32,
    /// Heap bytes apply may allocate, or 0 for a safe share of physical memory.
    pub memory_limit: u64,
    pub verify_old: bool,
    pub progress: Option<ProgressCallback<'a>>,
    pub cancel: Option<&'a Cancel>,
}

impl Default for ApplyOptions<'_> {
    fn default() -> Self {
        Self {
            threads: 0,
            memory_limit: 0,
            verify_old: true,
            progress: None,
            cancel: None,
        }
    }
}

#[derive(Clone, Copy, Default)]
pub struct TreeOptions {
    pub backup: bool,
    pub flush: bool,
    pub times: bool,
    pub overwrite: bool,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PatchInfo {
    pub version: u32,
    pub old_size: u64,
    pub new_size: u64,
    pub old_hash: [u8; 32],
    pub new_hash: [u8; 32],
    pub hash_size: u32,
    pub chunks: u64,
    pub memory: u64,
    pub executable_aware: bool,
    pub executable_format: i32,
    pub instruction_set: i32,
    pub executable_elements: u64,
    pub map_blocks: u64,
    pub changed_fields: u64,
    pub executable_rules: u64,
    pub compressed_streams: u64,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TreeInfo {
    pub files: u64,
    pub folders: u64,
    pub links: u64,
    pub kept: u64,
    pub copied: u64,
    pub rebuilt: u64,
    pub removed: u64,
    pub read: u64,
    pub patch: PatchInfo,
}

fn new_error() -> sys::Error {
    sys::Error {
        code: 0,
        system_error: 0,
        offset: 0,
        reserved: [0; 4],
        detail: [0; 512],
    }
}

fn check(status: c_int, error: &sys::Error) -> Result<()> {
    if status == 0 {
        return Ok(());
    }
    let detail = unsafe { CStr::from_ptr(error.detail.as_ptr()) }
        .to_string_lossy()
        .into_owned();
    Err(Error {
        code: ErrorCode::from_raw(status),
        offset: error.offset,
        detail,
    })
}

unsafe extern "C" fn report(context: *mut c_void, progress: *const sys::Progress) -> c_int {
    let callback = &*(context as *const ProgressCallback<'_>);
    let progress = &*progress;
    let phase = match progress.phase {
        0 => Phase::Search,
        1 => Phase::Encode,
        2 => Phase::Check,
        3 => Phase::Rebuild,
        4 => Phase::Write,
        5 => Phase::Scan,
        6 => Phase::Stage,
        7 => Phase::Commit,
        other => Phase::Unknown(other),
    };
    // A panic must not cross into C: it stops the call instead.
    let stop = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        callback(Progress {
            phase,
            done: progress.done,
            total: progress.total,
        })
    }));
    c_int::from(stop.unwrap_or(true))
}

/// A zero-filled C struct whose first field, its size, is set: every option's default.
fn sized<T>() -> T {
    let mut raw: T = unsafe { std::mem::zeroed() };
    unsafe { *(&mut raw as *mut T).cast::<usize>() = std::mem::size_of::<T>() };
    raw
}

fn empty_info() -> sys::PatchInfo {
    let mut info: sys::PatchInfo = unsafe { std::mem::zeroed() };
    info.size = std::mem::size_of::<sys::PatchInfo>();
    info
}

fn patch_info(raw: &sys::PatchInfo) -> PatchInfo {
    PatchInfo {
        version: raw.version,
        old_size: raw.old_size,
        new_size: raw.new_size,
        old_hash: raw.old_hash,
        new_hash: raw.new_hash,
        hash_size: raw.hash_size,
        chunks: raw.chunks,
        memory: raw.memory,
        executable_aware: raw.executable_aware != 0,
        executable_format: raw.executable_format,
        instruction_set: raw.instruction_set,
        executable_elements: raw.executable_elements,
        map_blocks: raw.map_blocks,
        changed_fields: raw.changed_fields,
        executable_rules: raw.executable_rules,
        compressed_streams: raw.compressed_streams,
    }
}

fn tree_info(raw: &sys::TreeInfo, patch: &sys::PatchInfo) -> TreeInfo {
    TreeInfo {
        files: raw.files,
        folders: raw.folders,
        links: raw.links,
        kept: raw.kept,
        copied: raw.copied,
        rebuilt: raw.rebuilt,
        removed: raw.removed,
        read: raw.read,
        patch: patch_info(patch),
    }
}

fn c_path(path: &Path) -> Result<CString> {
    let text = path.to_str().ok_or_else(|| Error {
        code: ErrorCode::InvalidArgument,
        offset: 0,
        detail: format!("{} is not valid UTF-8", path.display()),
    })?;
    CString::new(text).map_err(|_| Error {
        code: ErrorCode::InvalidArgument,
        offset: 0,
        detail: format!("{text} holds a zero byte"),
    })
}

fn raw_diff_options(
    options: &DiffOptions<'_>,
    callback: &Option<ProgressCallback<'_>>,
) -> sys::DiffOptions {
    let mut raw: sys::DiffOptions = sized();
    raw.profile = options.profile.map_or(0, |profile| profile as c_int);
    raw.level = options.level;
    raw.codec = options.codec.map_or(0, |codec| codec as c_int);
    raw.threads = options.threads;
    raw.memory_budget = options.memory_budget;
    raw.no_executable_aware = c_int::from(options.general_only);
    raw.no_transform_streams = c_int::from(options.keep_streams);
    if let Some(callback) = callback {
        raw.progress = Some(report);
        raw.progress_context = callback as *const ProgressCallback<'_> as *mut c_void;
    }
    raw.cancel = options.cancel.map_or(ptr::null_mut(), |cancel| cancel.0);
    raw
}

fn raw_apply_options(
    options: &ApplyOptions<'_>,
    callback: &Option<ProgressCallback<'_>>,
) -> sys::ApplyOptions {
    let mut raw: sys::ApplyOptions = sized();
    raw.threads = options.threads;
    raw.memory_limit = options.memory_limit;
    raw.no_verify_old = c_int::from(!options.verify_old);
    if let Some(callback) = callback {
        raw.progress = Some(report);
        raw.progress_context = callback as *const ProgressCallback<'_> as *mut c_void;
    }
    raw.cancel = options.cancel.map_or(ptr::null_mut(), |cancel| cancel.0);
    raw
}

fn raw_tree_options(options: &TreeOptions) -> sys::TreeOptions {
    let mut raw: sys::TreeOptions = sized();
    raw.backup = c_int::from(options.backup);
    raw.flush = c_int::from(options.flush);
    raw.times = c_int::from(options.times);
    raw.overwrite = c_int::from(options.overwrite);
    raw
}

pub fn version() -> &'static str {
    unsafe { CStr::from_ptr(sys::weld_version()) }
        .to_str()
        .unwrap_or("")
}

/// A patch that turns `old` into `new`.
pub fn diff(old: &[u8], new: &[u8], options: &DiffOptions<'_>) -> Result<Vec<u8>> {
    let callback = options.progress;
    let raw = raw_diff_options(options, &callback);
    let mut patch: *mut u8 = ptr::null_mut();
    let mut size = 0usize;
    let mut error = new_error();
    let status = unsafe {
        sys::weld_diff_buffer(
            old.as_ptr(),
            old.len(),
            new.as_ptr(),
            new.len(),
            &mut patch,
            &mut size,
            &raw,
            &mut error,
        )
    };
    check(status, &error)?;
    let out = unsafe { std::slice::from_raw_parts(patch, size) }.to_vec();
    unsafe { sys::weld_free(patch.cast()) };
    Ok(out)
}

pub fn inspect(patch: &[u8]) -> Result<PatchInfo> {
    let mut info = empty_info();
    let mut error = new_error();
    check(
        unsafe { sys::weld_inspect(patch.as_ptr(), patch.len(), &mut info, &mut error) },
        &error,
    )?;
    Ok(patch_info(&info))
}

/// Checks what of the patch does not need the old file.
pub fn verify(patch: &[u8]) -> Result<PatchInfo> {
    let raw = raw_apply_options(&ApplyOptions::default(), &None);
    let mut info = empty_info();
    let mut error = new_error();
    check(
        unsafe { sys::weld_verify(patch.as_ptr(), patch.len(), &raw, &mut info, &mut error) },
        &error,
    )?;
    Ok(patch_info(&info))
}

/// Rebuilds the new file into `out`, which must hold exactly its size.
pub fn apply_into(
    old: &[u8],
    patch: &[u8],
    out: &mut [u8],
    options: &ApplyOptions<'_>,
) -> Result<()> {
    let callback = options.progress;
    let raw = raw_apply_options(options, &callback);
    let mut error = new_error();
    let status = unsafe {
        sys::weld_apply(
            old.as_ptr(),
            old.len(),
            patch.as_ptr(),
            patch.len(),
            out.as_mut_ptr(),
            out.len(),
            &raw,
            &mut error,
        )
    };
    check(status, &error)
}

/// The new file that `patch` makes from `old`.
pub fn apply(old: &[u8], patch: &[u8], options: &ApplyOptions<'_>) -> Result<Vec<u8>> {
    let raw = raw_apply_options(options, &None);
    let mut new_size = 0u64;
    let mut error = new_error();
    let status =
        unsafe { sys::weld_apply_size(patch.as_ptr(), patch.len(), &raw, &mut new_size, &mut error) };
    check(status, &error)?;
    let size = usize::try_from(new_size).map_err(|_| Error {
        code: ErrorCode::Limits,
        offset: 0,
        detail: "the new file does not fit in memory".into(),
    })?;
    let mut out = vec![0u8; size];
    apply_into(old, patch, &mut out, options)?;
    Ok(out)
}

fn file_options(overwrite: bool) -> sys::FileOptions {
    let mut raw: sys::FileOptions = sized();
    raw.overwrite = c_int::from(overwrite);
    raw
}

pub fn diff_file(
    old: &Path,
    new: &Path,
    patch: &Path,
    overwrite: bool,
    options: &DiffOptions<'_>,
) -> Result<()> {
    let (old, new, patch) = (c_path(old)?, c_path(new)?, c_path(patch)?);
    let callback = options.progress;
    let raw = raw_diff_options(options, &callback);
    let files = file_options(overwrite);
    let mut error = new_error();
    let status = unsafe {
        sys::weld_diff_file(
            old.as_ptr(),
            new.as_ptr(),
            patch.as_ptr(),
            &raw,
            &files,
            &mut error,
        )
    };
    check(status, &error)
}

pub fn apply_file(
    old: &Path,
    patch: &Path,
    new: &Path,
    overwrite: bool,
    options: &ApplyOptions<'_>,
) -> Result<()> {
    let (old, patch, new) = (c_path(old)?, c_path(patch)?, c_path(new)?);
    let callback = options.progress;
    let raw = raw_apply_options(options, &callback);
    let files = file_options(overwrite);
    let mut error = new_error();
    let status = unsafe {
        sys::weld_apply_file(
            old.as_ptr(),
            patch.as_ptr(),
            new.as_ptr(),
            &raw,
            &files,
            &mut error,
        )
    };
    check(status, &error)
}

/// Rebuilds the new file over `file`, journaled so that a call after a crash goes on.
pub fn apply_in_place(file: &Path, patch: &Path, options: &ApplyOptions<'_>) -> Result<()> {
    let (file, patch) = (c_path(file)?, c_path(patch)?);
    let callback = options.progress;
    let raw = raw_apply_options(options, &callback);
    let in_place: sys::InPlaceOptions = sized();
    let mut error = new_error();
    let status = unsafe {
        sys::weld_apply_in_place(file.as_ptr(), patch.as_ptr(), &raw, &in_place, &mut error)
    };
    check(status, &error)
}

pub fn inspect_file(patch: &Path) -> Result<PatchInfo> {
    let patch = c_path(patch)?;
    let mut info = empty_info();
    let mut error = new_error();
    check(
        unsafe { sys::weld_inspect_file(patch.as_ptr(), &mut info, &mut error) },
        &error,
    )?;
    Ok(patch_info(&info))
}

/// With an old file, also rebuilds the new file without keeping it.
pub fn verify_file(patch: &Path, old: Option<&Path>) -> Result<PatchInfo> {
    let patch = c_path(patch)?;
    let old = old.map(c_path).transpose()?;
    let raw = raw_apply_options(&ApplyOptions::default(), &None);
    let mut info = empty_info();
    let mut error = new_error();
    let old_ptr: *const c_char = old.as_ref().map_or(ptr::null(), |o| o.as_ptr());
    check(
        unsafe { sys::weld_verify_file(patch.as_ptr(), old_ptr, &raw, &mut info, &mut error) },
        &error,
    )?;
    Ok(patch_info(&info))
}

pub fn diff_tree(
    old: &Path,
    new: &Path,
    patch: &Path,
    tree: &TreeOptions,
    options: &DiffOptions<'_>,
) -> Result<()> {
    let (old, new, patch) = (c_path(old)?, c_path(new)?, c_path(patch)?);
    let callback = options.progress;
    let raw = raw_diff_options(options, &callback);
    let trees = raw_tree_options(tree);
    let mut error = new_error();
    let status = unsafe {
        sys::weld_diff_tree(
            old.as_ptr(),
            new.as_ptr(),
            patch.as_ptr(),
            &raw,
            &trees,
            &mut error,
        )
    };
    check(status, &error)
}

pub fn apply_tree(
    tree: &Path,
    patch: &Path,
    tree_options: &TreeOptions,
    options: &ApplyOptions<'_>,
) -> Result<()> {
    let (tree, patch) = (c_path(tree)?, c_path(patch)?);
    let callback = options.progress;
    let raw = raw_apply_options(options, &callback);
    let trees = raw_tree_options(tree_options);
    let mut error = new_error();
    check(
        unsafe { sys::weld_apply_tree(tree.as_ptr(), patch.as_ptr(), &raw, &trees, &mut error) },
        &error,
    )
}

pub fn rollback_tree(tree: &Path) -> Result<()> {
    let tree = c_path(tree)?;
    let mut error = new_error();
    check(
        unsafe { sys::weld_rollback_tree(tree.as_ptr(), ptr::null(), &mut error) },
        &error,
    )
}

pub fn inspect_tree(patch: &Path) -> Result<TreeInfo> {
    let patch = c_path(patch)?;
    let mut info: sys::TreeInfo = sized();
    let mut inner = empty_info();
    let mut error = new_error();
    check(
        unsafe { sys::weld_inspect_tree(patch.as_ptr(), &mut info, &mut inner, &mut error) },
        &error,
    )?;
    Ok(tree_info(&info, &inner))
}

/// With an old tree, also rebuilds what `apply_tree` would without writing it.
pub fn verify_tree(patch: &Path, old: Option<&Path>) -> Result<TreeInfo> {
    let patch = c_path(patch)?;
    let old = old.map(c_path).transpose()?;
    let raw = raw_apply_options(&ApplyOptions::default(), &None);
    let mut info: sys::TreeInfo = sized();
    let mut inner = empty_info();
    let mut error = new_error();
    let old_ptr: *const c_char = old.as_ref().map_or(ptr::null(), |o| o.as_ptr());
    check(
        unsafe {
            sys::weld_verify_tree(
                patch.as_ptr(),
                old_ptr,
                &raw,
                &mut info,
                &mut inner,
                &mut error,
            )
        },
        &error,
    )?;
    Ok(tree_info(&info, &inner))
}
