//! FFI ke NDK: AHardwareBuffer (+ helper JNI), ANativeWindow, dan ARect.
//! Port dari android/hardware_buffer.h, hardware_buffer_jni.h, native_window_jni.h,
//! native_window.h, rect.h (NDK r28).

#[cfg(target_os = "android")]
use std::os::raw::{c_int, c_void};

/// android/hardware_buffer.h — opaque handle (tidak pernah diinstansiasi).
pub enum AHardwareBuffer {}

/// android/native_window.h — opaque handle (tidak pernah diinstansiasi).
pub enum ANativeWindow {}

/// android/rect.h
#[repr(C)]
#[derive(Copy, Clone, Default, Debug)]
pub struct ARect {
    pub left: i32,
    pub top: i32,
    pub right: i32,
    pub bottom: i32,
}

/// android/hardware_buffer.h — layout NDK r28 (format adalah u32, bukan u64).
#[repr(C)]
#[derive(Copy, Clone, Default, Debug)]
pub struct AHardwareBufferDesc {
    pub width: u32,
    pub height: u32,
    pub layers: u32,
    pub format: u32,
    pub usage: u64,
    pub stride: u32,
    pub rfu0: u32,
    pub rfu1: u64,
}

pub const AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM: u32 = 1;
pub const AHARDWAREBUFFER_FORMAT_R5G6B5_UNORM: u32 = 4;
pub const AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT: u32 = 0x16;
pub const AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN: u64 = 3;

#[cfg(target_os = "android")]
extern "C" {
    pub fn AHardwareBuffer_acquire(buffer: *mut AHardwareBuffer);
    pub fn AHardwareBuffer_release(buffer: *mut AHardwareBuffer);
    pub fn AHardwareBuffer_describe(
        buffer: *const AHardwareBuffer,
        out_desc: *mut AHardwareBufferDesc,
    );
    pub fn AHardwareBuffer_lock(
        buffer: *mut AHardwareBuffer,
        usage: u64,
        fence: i32,
        rect: *const ARect,
        out_va: *mut *mut c_void,
    ) -> c_int;
    pub fn AHardwareBuffer_unlock(buffer: *mut AHardwareBuffer, out_fence: *mut i32) -> c_int;

    /// android/hardware_buffer_jni.h — mengambil referensi; pemanggil harus
    /// melepasnya dengan AHardwareBuffer_release.
    pub fn AHardwareBuffer_fromHardwareBuffer(
        env: *mut c_void,
        hardware_buffer_obj: *mut c_void,
    ) -> *mut AHardwareBuffer;

    /// android/native_window_jni.h
    pub fn ANativeWindow_fromSurface(env: *mut c_void, surface: *mut c_void) -> *mut ANativeWindow;

    /// android/native_window.h
    pub fn ANativeWindow_release(window: *mut ANativeWindow);
    pub fn ANativeWindow_getWidth(window: *const ANativeWindow) -> i32;
    pub fn ANativeWindow_getHeight(window: *const ANativeWindow) -> i32;
}

// Stub host (non-Android): simbol NDK tidak ada di Linux; unit test murni
// (ring/report) tidak pernah memanggilnya, jadi unimplemented! aman.
#[cfg(not(target_os = "android"))]
#[allow(non_snake_case)]
mod host_stubs {
    use super::{AHardwareBuffer, AHardwareBufferDesc, ANativeWindow, ARect};
    use std::os::raw::{c_int, c_void};

    pub unsafe fn AHardwareBuffer_acquire(_buffer: *mut AHardwareBuffer) {}
    pub unsafe fn AHardwareBuffer_release(_buffer: *mut AHardwareBuffer) {}
    pub unsafe fn AHardwareBuffer_describe(
        _buffer: *const AHardwareBuffer,
        _out_desc: *mut AHardwareBufferDesc,
    ) {
    }
    pub unsafe fn AHardwareBuffer_lock(
        _buffer: *mut AHardwareBuffer,
        _usage: u64,
        _fence: i32,
        _rect: *const ARect,
        _out_va: *mut *mut c_void,
    ) -> c_int {
        unimplemented!("NDK stub on host")
    }
    pub unsafe fn AHardwareBuffer_unlock(_buffer: *mut AHardwareBuffer, _out_fence: *mut i32) -> c_int {
        unimplemented!("NDK stub on host")
    }
    pub unsafe fn AHardwareBuffer_fromHardwareBuffer(
        _env: *mut c_void,
        _hardware_buffer_obj: *mut c_void,
    ) -> *mut AHardwareBuffer {
        unimplemented!("NDK stub on host")
    }
    pub unsafe fn ANativeWindow_fromSurface(
        _env: *mut c_void,
        _surface: *mut c_void,
    ) -> *mut ANativeWindow {
        unimplemented!("NDK stub on host")
    }
    pub unsafe fn ANativeWindow_release(_window: *mut ANativeWindow) {}
    pub unsafe fn ANativeWindow_getWidth(_window: *const ANativeWindow) -> i32 {
        unimplemented!("NDK stub on host")
    }
    pub unsafe fn ANativeWindow_getHeight(_window: *const ANativeWindow) -> i32 {
        unimplemented!("NDK stub on host")
    }
}
#[cfg(not(target_os = "android"))]
pub use host_stubs::*;

/// Konversi half-float -> f32; port persis dari vkbench.cpp:122.
pub fn half_to_float(h: u16) -> f32 {
    let s = ((h >> 15) & 1) as u32;
    let e = ((h >> 10) & 0x1f) as u32;
    let m = (h & 0x3ff) as u32;
    let bits: u32 = if e == 0 {
        if m == 0 {
            s << 31
        } else {
            let mut ee: i32 = 127 - 15 + 1;
            let mut mm = m;
            while (mm & 0x400) == 0 {
                mm <<= 1;
                ee -= 1;
            }
            mm &= 0x3ff;
            (s << 31) | ((ee as u32) << 23) | (mm << 13)
        }
    } else if e == 31 {
        (s << 31) | 0x7f80_0000 | (m << 13)
    } else {
        (s << 31) | ((e - 15 + 127) << 23) | (m << 13)
    };
    f32::from_bits(bits)
}