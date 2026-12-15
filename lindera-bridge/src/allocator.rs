use std::alloc::{GlobalAlloc, Layout, System};
use std::ffi::c_void;
use std::sync::OnceLock;
use std::thread;
use std::time::{Duration, Instant};

pub type AllocFn = unsafe extern "C" fn(usize, usize) -> *mut c_void;
pub type FreeFn = unsafe extern "C" fn(*mut c_void);
pub type AllocFailureFn = unsafe extern "C" fn(usize, usize);

pub struct Callbacks {
    pub alloc: AllocFn,
    pub free: FreeFn,
    pub on_failure: AllocFailureFn,
}

pub static CALLBACKS: OnceLock<Callbacks> = OnceLock::new();

#[global_allocator]
static ALLOCATOR: BridgeAllocator = BridgeAllocator;

struct BridgeAllocator;

impl Callbacks {
    #[cold]
    unsafe fn retry(&self, layout: Layout) -> *mut u8 {
        let mut last_report = Instant::now();
        loop {
            thread::sleep(Duration::from_millis(10));
            let ptr = unsafe { (self.alloc)(layout.size(), layout.align()) };
            if !ptr.is_null() {
                return ptr.cast();
            }
            if last_report.elapsed() >= Duration::from_secs(10) {
                unsafe { (self.on_failure)(layout.size(), layout.align()) };
                last_report = Instant::now();
            }
        }
    }
}

// The prefix records which allocator owns the block, including Rust runtime
// allocations made before registration and released after registration.
unsafe impl GlobalAlloc for BridgeAllocator {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        let Ok((block, offset)) = Layout::new::<Option<FreeFn>>().extend(layout) else {
            return std::ptr::null_mut();
        };
        let (base, free) = match CALLBACKS.get() {
            Some(callbacks) => {
                let mut ptr = unsafe { (callbacks.alloc)(block.size(), block.align()) }.cast::<u8>();
                if ptr.is_null() {
                    ptr = unsafe { callbacks.retry(block) };
                }
                (ptr, Some(callbacks.free))
            }
            None => (unsafe { System.alloc(block) }, None),
        };
        if base.is_null() {
            return base;
        }
        unsafe {
            base.cast::<Option<FreeFn>>().write(free);
            base.add(offset)
        }
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        // The same layout was successfully extended in alloc.
        let Ok((block, offset)) = Layout::new::<Option<FreeFn>>().extend(layout) else {
            std::process::abort();
        };
        let base = unsafe { ptr.sub(offset) };
        match unsafe { base.cast::<Option<FreeFn>>().read() } {
            Some(free) => unsafe { free(base.cast()) },
            None => unsafe { System.dealloc(base, block) },
        }
    }
}
