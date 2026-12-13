//! Shared C types and error codes.

use std::ffi::c_char;

/// ABI version.
pub const GLASS_ENGINE_ABI_VERSION: u32 = 1;

/// Opaque engine handle.
#[repr(C)]
pub struct GlassEngine {
    _private: [u8; 0],
}

/// Opaque scene handle.
#[repr(C)]
pub struct GlassScene {
    _private: [u8; 0],
}

pub type GlassId = u64;
pub type GlassContainerId = u64;

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct Rect {
    pub x: f32,
    pub y: f32,
    pub w: f32,
    pub h: f32,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct Color {
    pub r: f32,
    pub g: f32,
    pub b: f32,
    pub a: f32,
}

/// Error codes returned by FFI functions.
#[repr(i32)]
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum GlassError {
    Ok = 0,
    NullPointer = 1,
    InvalidArgument = 2,
    DeviceCreationFailed = 3,
    RenderFailed = 4,
    ConfigError = 5,
    NotFound = 6,
    Unknown = 99,
}

impl GlassError {
    pub fn as_i32(self) -> i32 {
        self as i32
    }
}

/// Thread-local last error string storage.
static mut LAST_ERROR: Option<String> = None;

pub fn set_last_error(msg: impl Into<String>) {
    unsafe {
        LAST_ERROR = Some(msg.into());
    }
}

pub fn clear_last_error() {
    unsafe {
        LAST_ERROR = None;
    }
}

/// # Safety
/// Caller must ensure buffer is valid for at least `cap` bytes.
pub unsafe fn last_error_copy(buf: *mut c_char, cap: usize) -> usize {
    unsafe {
        let s = unsafe {
            match &*(&raw const LAST_ERROR) {
                Some(s) => s.as_str(),
                None => "",
            }
        };
        let bytes = s.as_bytes();
        if buf.is_null() || cap == 0 {
            return bytes.len() + 1;
        }
        let n = bytes.len().min(cap - 1);
        std::ptr::copy_nonoverlapping(bytes.as_ptr(), buf as *mut u8, n);
        *buf.add(n) = 0;
        bytes.len() + 1
    }
}
