mod allocator;
mod presets;

use std::borrow::Cow;
use std::ffi::{CStr, c_char};
use std::panic::{AssertUnwindSafe, catch_unwind};
use std::path::Path;
use std::{ptr, slice, str};

use allocator::{AllocFailureFn, AllocFn, CALLBACKS, Callbacks, FreeFn};
use lindera::analysis::worker::AnalysisWorker;
use lindera::dictionary::load_fs_dictionary_with_options;
use lindera::error::{LinderaError, LinderaErrorKind};
use lindera::mode::Mode;
use lindera::segmenter::Segmenter;
use presets::Language;
pub use presets::ObLinderaWorkerOptions;

const OK: i32 = 0;
const INVALID_ARGUMENT: i32 = 1;
const NOT_INITIALIZED: i32 = 2;
const ALREADY_INITIALIZED: i32 = 3;
const IO_ERROR: i32 = 4;
const DICTIONARY_ERROR: i32 = 5;
const ANALYSIS_ERROR: i32 = 6;
const PANIC: i32 = 7;

const JAPANESE: i32 = 1;
const KOREAN: i32 = 2;

#[repr(C)]
pub struct ObLinderaError {
    message: [u8; 256],
}

#[repr(C)]
pub struct ObLinderaToken {
    offset: usize,
    length: usize,
    position: usize,
}

#[repr(C)]
pub struct ObLinderaResult {
    text: *const u8,
    text_length: usize,
    tokens: *const ObLinderaToken,
    count: usize,
}

impl ObLinderaResult {
    const EMPTY: Self = Self {
        text: ptr::null(),
        text_length: 0,
        tokens: ptr::null(),
        count: 0,
    };
}

pub struct ObLinderaSegmenter {
    language: Language,
    segmenter: Segmenter,
}

pub struct ObLinderaWorker {
    engine: Option<AnalysisWorker>,
    text: Vec<u8>,
    tokens: Vec<ObLinderaToken>,
}

struct Failure(i32, Cow<'static, str>);

impl Failure {
    fn new(code: i32, message: impl Into<Cow<'static, str>>) -> Self {
        Self(code, message.into())
    }

    fn from_lindera(error: LinderaError, fallback: i32) -> Self {
        let code = match error.kind() {
            LinderaErrorKind::Io | LinderaErrorKind::NotFound => IO_ERROR,
            _ => fallback,
        };
        Self::new(code, error.to_string())
    }
}

// All exported functions use this boundary. The C caller owns the optional
// message buffer, including when registration or dictionary loading fails.
unsafe fn boundary(
    error: *mut ObLinderaError,
    operation: impl FnOnce() -> Result<(), Failure>,
) -> i32 {
    let result = catch_unwind(AssertUnwindSafe(operation)).unwrap_or_else(|payload| {
        // A custom panic payload may itself panic on drop.
        if let Err(second) = catch_unwind(AssertUnwindSafe(|| drop(payload))) {
            std::mem::forget(second);
        }
        Err(Failure::new(PANIC, "panic in the Lindera bridge"))
    });
    let (code, message) = match result {
        Ok(()) => (OK, Cow::Borrowed("")),
        Err(Failure(code, message)) => (code, message),
    };
    if !error.is_null() {
        let mut buffer = ObLinderaError { message: [0; 256] };
        let mut end = message.len().min(buffer.message.len() - 1);
        while !message.is_char_boundary(end) {
            end -= 1;
        }
        buffer.message[..end].copy_from_slice(&message.as_bytes()[..end]);
        unsafe { error.write(buffer) };
    }
    code
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn ob_lindera_register_allocator(
    alloc: Option<AllocFn>,
    free_fn: Option<FreeFn>,
    on_failure: Option<AllocFailureFn>,
    error: *mut ObLinderaError,
) -> i32 {
    unsafe {
        boundary(error, || {
            let (Some(alloc), Some(free), Some(on_failure)) = (alloc, free_fn, on_failure) else {
                return Err(Failure::new(INVALID_ARGUMENT, "allocator callbacks must be non-null"));
            };
            CALLBACKS
                .set(Callbacks { alloc, free, on_failure })
                .map_err(|_| Failure::new(ALREADY_INITIALIZED, "allocator already registered"))
        })
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn ob_lindera_segmenter_load(
    language: i32,
    path: *const c_char,
    out: *mut *mut ObLinderaSegmenter,
    error: *mut ObLinderaError,
) -> i32 {
    unsafe {
        boundary(error, || {
            if out.is_null() {
                return Err(Failure::new(INVALID_ARGUMENT, "null segmenter output"));
            }
            out.write(ptr::null_mut());
            if CALLBACKS.get().is_none() {
                return Err(Failure::new(NOT_INITIALIZED, "register the allocator first"));
            }
            if path.is_null() {
                return Err(Failure::new(INVALID_ARGUMENT, "null dictionary path"));
            }
            let path = CStr::from_ptr(path)
                .to_str()
                .map_err(|_| Failure::new(INVALID_ARGUMENT, "dictionary path is not UTF-8"))?;
            if path.is_empty() {
                return Err(Failure::new(INVALID_ARGUMENT, "empty dictionary path"));
            }
            let (language, name) = match language {
                JAPANESE => (Language::Japanese, "ipadic"),
                KOREAN => (Language::Korean, "ko-dic"),
                _ => return Err(Failure::new(INVALID_ARGUMENT, "unsupported language")),
            };
            let dictionary = load_fs_dictionary_with_options(Path::new(path), false)
                .map_err(|e| Failure::from_lindera(e, DICTIONARY_ERROR))?;
            if dictionary.metadata.name != name {
                let message = format!("expected dictionary {name}, found {}", dictionary.metadata.name);
                return Err(Failure::new(DICTIONARY_ERROR, message));
            }
            // Keep punctuation/symbols in KATAKANA/HANGUL/ALPHA categories from merging into unknown words.
            let break_chars = match language {
                Language::Japanese => "\u{30fb}\u{00d7}\u{00f7}",
                Language::Korean => "\u{30fb}\u{318d}\u{00d7}\u{00f7}",
            };
            let segmenter = Segmenter::new(Mode::Normal, dictionary, None)
                .break_characters(break_chars);
            out.write(Box::into_raw(Box::new(ObLinderaSegmenter { language, segmenter })));
            Ok(())
        })
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn ob_lindera_worker_create(
    segmenter: *const ObLinderaSegmenter,
    options: *const ObLinderaWorkerOptions,
    out: *mut *mut ObLinderaWorker,
    error: *mut ObLinderaError,
) -> i32 {
    unsafe {
        boundary(error, || {
            if out.is_null() {
                return Err(Failure::new(INVALID_ARGUMENT, "null worker output"));
            }
            out.write(ptr::null_mut());
            let segmenter = segmenter.as_ref()
                .ok_or_else(|| Failure::new(INVALID_ARGUMENT, "null segmenter"))?;
            let options = options.as_ref().copied()
                .ok_or_else(|| Failure::new(INVALID_ARGUMENT, "null worker options"))?;
            let engine = options.create_worker(segmenter.language, &segmenter.segmenter)?;
            out.write(Box::into_raw(Box::new(ObLinderaWorker {
                engine: Some(engine),
                text: Vec::new(),
                tokens: Vec::new(),
            })));
            Ok(())
        })
    }
}

impl ObLinderaWorker {
    fn tokenize(&mut self, input: &str) -> Result<ObLinderaResult, Failure> {
        // An unwind drops the in-flight engine and leaves the handle poisoned.
        let mut engine = self.engine.take().ok_or_else(|| {
            Failure::new(PANIC, "worker unusable after panic; recreate it")
        })?;
        let result = engine.tokenize(input).map(|tokens| {
            self.tokens.reserve(tokens.len());
            for token in tokens {
                let surface = token.surface.as_bytes();
                self.tokens.push(ObLinderaToken {
                    offset: self.text.len(),
                    length: surface.len(),
                    position: token.position,
                });
                self.text.extend_from_slice(surface);
            }
        });
        self.engine = Some(engine);
        result.map_err(|e| Failure::from_lindera(e, ANALYSIS_ERROR))?;
        if self.tokens.is_empty() {
            Ok(ObLinderaResult::EMPTY)
        } else {
            Ok(ObLinderaResult {
                text: self.text.as_ptr(),
                text_length: self.text.len(),
                tokens: self.tokens.as_ptr(),
                count: self.tokens.len(),
            })
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn ob_lindera_tokenize(
    worker: *mut ObLinderaWorker,
    input: *const u8,
    length: usize,
    out: *mut ObLinderaResult,
    error: *mut ObLinderaError,
) -> i32 {
    unsafe {
        boundary(error, || {
            if out.is_null() {
                return Err(Failure::new(INVALID_ARGUMENT, "null result output"));
            }
            out.write(ObLinderaResult::EMPTY);
            let worker = worker.as_mut()
                .ok_or_else(|| Failure::new(INVALID_ARGUMENT, "null worker"))?;
            worker.text.clear();
            worker.tokens.clear();
            let bytes = if length == 0 {
                &[]
            } else if input.is_null() || length > isize::MAX as usize {
                return Err(Failure::new(INVALID_ARGUMENT, "invalid input pointer or length"));
            } else {
                slice::from_raw_parts(input, length)
            };
            let text = str::from_utf8(bytes)
                .map_err(|_| Failure::new(INVALID_ARGUMENT, "input is not UTF-8"))?;
            out.write(worker.tokenize(text)?);
            Ok(())
        })
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn ob_lindera_worker_destroy(
    worker: *mut ObLinderaWorker,
    error: *mut ObLinderaError,
) -> i32 {
    unsafe {
        boundary(error, || {
            if !worker.is_null() {
                drop(Box::from_raw(worker));
            }
            Ok(())
        })
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn ob_lindera_segmenter_destroy(
    segmenter: *mut ObLinderaSegmenter,
    error: *mut ObLinderaError,
) -> i32 {
    unsafe {
        boundary(error, || {
            if !segmenter.is_null() {
                drop(Box::from_raw(segmenter));
            }
            Ok(())
        })
    }
}
