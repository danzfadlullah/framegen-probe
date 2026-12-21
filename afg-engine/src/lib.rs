//! afg-engine — mesin frame generation M4 (Rust).
//!
//! Task 3: self-test mode 0 (impor AHB → Vulkan, setara M1 untuk jalur Rust).
//! Entri engine nyata datang di Task 6-7 sesuai plan.

#![allow(deprecated)] // env.get_array_elements — API penggantian belum stabil di 0.22.

pub mod ahb;
pub mod ffi;
pub mod ring;
pub mod selftest;
pub mod vk;

use jni::elements::ReleaseMode;
use jni::objects::{JClass, JFloatArray, JIntArray, JObject, JString};
use jni::sys::{jint, jlong};
use jni::EnvUnowned;
use std::ffi::c_void;

use jni::errors::ThrowRuntimeExAndDefault;

/// Kerangka Task 2: versi pustaka engine.
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineVersion<'local>(
    mut unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
) -> JString<'local> {
    unowned_env
        .with_env(|env| -> jni::errors::Result<_> { env.new_string("afg-engine v62") })
        .resolve::<ThrowRuntimeExAndDefault>()
}

/// Inisialisasi konteks self-test. 0 = gagal (lihat nativeEngineLastError).
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineSelfTestInit<'local>(
    mut unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
) -> jlong {
    unowned_env
        .with_env(|_env| -> jni::errors::Result<jlong> {
            match selftest::SelfTest::new() {
                Ok(st) => {
                    selftest::set_last_error("");
                    Ok(Box::into_raw(Box::new(st)) as *mut c_void as jlong)
                }
                Err(e) => {
                    selftest::set_last_error(&e);
                    Ok(0)
                }
            }
        })
        .resolve::<ThrowRuntimeExAndDefault>()
}

/// Impor + sampling satu buffer (port nativeAhbImport). vals[16], rgb[64].
/// 0 = ok; negatif = galat (kode sama dengan nativeAhbImport).
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineSelfTestImport<'local>(
    mut unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
    ctx: jlong,
    hb: JObject<'local>,
    vals: JIntArray<'local>,
    rgb: JFloatArray<'local>,
) -> jint {
    unowned_env
        .with_env(|env| -> jni::errors::Result<jint> {
            if ctx == 0 {
                selftest::set_last_error("null ctx");
                return Ok(-1);
            }
            let st = unsafe { &mut *(ctx as *mut selftest::SelfTest) };
            let ahb = unsafe {
                ffi::AHardwareBuffer_fromHardwareBuffer(
                    env.get_raw().cast::<c_void>(),
                    hb.as_raw().cast::<c_void>(),
                )
            };
            if ahb.is_null() {
                selftest::set_last_error("AHardwareBuffer_fromHardwareBuffer returned null");
                return Ok(-1);
            }
            let mut vals_buf = [0i32; 16];
            let mut rgb_buf = [0f32; 64];
            let rc = ahb::import_sample(&mut st.ctx, ahb, &mut vals_buf, &mut rgb_buf);
            unsafe { ffi::AHardwareBuffer_release(ahb) };

            unsafe {
                let mut ve =
                    env.get_array_elements::<jni::sys::jint, _>(&vals, ReleaseMode::CopyBack)?;
                ve.as_ptr().copy_from_nonoverlapping(vals_buf.as_ptr(), 16);
                ve.commit()?;
                let mut re =
                    env.get_array_elements::<jni::sys::jfloat, _>(&rgb, ReleaseMode::CopyBack)?;
                re.as_ptr().copy_from_nonoverlapping(rgb_buf.as_ptr(), 64);
                re.commit()?;
            }
            Ok(rc)
        })
        .resolve::<ThrowRuntimeExAndDefault>()
}

/// Lepas konteks self-test.
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineSelfTestRelease<'local>(
    _unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
    ctx: jlong,
) {
    if ctx != 0 {
        unsafe { drop(Box::from_raw(ctx as *mut selftest::SelfTest)) };
    }
}

/// Pesan galat terakhir.
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineLastError<'local>(
    mut unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
) -> JString<'local> {
    let msg = selftest::last_error();
    unowned_env
        .with_env(move |env| -> jni::errors::Result<_> { env.new_string(&msg) })
        .resolve::<ThrowRuntimeExAndDefault>()
}

#[cfg(test)]
mod tests {
    #[test]
    fn it_builds() {
        assert!(true);
    }
}