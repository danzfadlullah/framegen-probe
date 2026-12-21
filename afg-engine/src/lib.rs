//! afg-engine — mesin frame generation M4 (Rust).
//!
//! Task 3: self-test mode 0 (impor AHB → Vulkan, setara M1 untuk jalur Rust).
//! Entri engine nyata datang di Task 6-7 sesuai plan.

#![allow(deprecated)] // env.get_array_elements — API penggantian belum stabil di 0.22.

pub mod ahb;
pub mod chain;
pub mod engine;
pub mod ffi;
pub mod report;
pub mod ring;
pub mod scheduler;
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

/// Inisialisasi rantai self-test mode 1. 0 = gagal (lihat nativeEngineLastError).
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineChainInit<'local>(
    mut unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
    width: jint,
    height: jint,
) -> jlong {
    unowned_env
        .with_env(|_env| -> jni::errors::Result<jlong> {
            match chain::Chain::new(width as u32, height as u32) {
                Ok(c) => {
                    selftest::set_last_error("");
                    Ok(Box::into_raw(Box::new(c)) as *mut c_void as jlong)
                }
                Err(e) => {
                    selftest::set_last_error(&e);
                    Ok(0)
                }
            }
        })
        .resolve::<ThrowRuntimeExAndDefault>()
}

/// Satu triple: rantai one level r1 + cross-fade; diff terhadap B.
/// m = {motion, err_chain, err_fade, t}; cost = {chain_p50, chain_p95,
/// fade_p50, fade_p95} µs. frames = submit berwaktu (3 pertama dibuang).
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineChainRun<'local>(
    mut unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
    ctx: jlong,
    hb_a: JObject<'local>,
    hb_b: JObject<'local>,
    hb_c: JObject<'local>,
    frames: jint,
    cost: JIntArray<'local>,
    m: JFloatArray<'local>,
) -> jint {
    unowned_env
        .with_env(|env| -> jni::errors::Result<jint> {
            if ctx == 0 {
                selftest::set_last_error("null ctx");
                return Ok(-1);
            }
            let ch = unsafe { &mut *(ctx as *mut chain::Chain) };
            let raw_env = env.get_raw().cast::<c_void>();
            let mut bufs = [std::ptr::null_mut::<ffi::AHardwareBuffer>(); 3];
            for (slot, obj) in bufs.iter_mut().zip([hb_a, hb_b, hb_c].into_iter()) {
                let p = unsafe {
                    ffi::AHardwareBuffer_fromHardwareBuffer(raw_env, obj.as_raw().cast::<c_void>())
                };
                if p.is_null() {
                    selftest::set_last_error("AHardwareBuffer_fromHardwareBuffer returned null");
                    for b in bufs.iter().take_while(|b| !b.is_null()) {
                        unsafe { ffi::AHardwareBuffer_release(*b) };
                    }
                    return Ok(-1);
                }
                *slot = p;
            }
            let mut cost_buf = [0i32; 4];
            let mut m_buf = [0f32; 4];
            let rc = ch.run(bufs[0], bufs[1], bufs[2], frames, &mut cost_buf, &mut m_buf);
            for b in bufs.iter() {
                unsafe { ffi::AHardwareBuffer_release(*b) };
            }
            if rc != 0 {
                return Ok(rc);
            }
            unsafe {
                let mut ce =
                    env.get_array_elements::<jni::sys::jint, _>(&cost, ReleaseMode::CopyBack)?;
                ce.as_ptr().copy_from_nonoverlapping(cost_buf.as_ptr(), 4);
                ce.commit()?;
                let mut me =
                    env.get_array_elements::<jni::sys::jfloat, _>(&m, ReleaseMode::CopyBack)?;
                me.as_ptr().copy_from_nonoverlapping(m_buf.as_ptr(), 4);
                me.commit()?;
            }
            Ok(rc)
        })
        .resolve::<ThrowRuntimeExAndDefault>()
}

/// Lepas rantai self-test.
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineChainRelease<'local>(
    _unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
    ctx: jlong,
) {
    if ctx != 0 {
        unsafe { drop(Box::from_raw(ctx as *mut chain::Chain)) };
    }
}

// ---------------------------------------------------------------- engine (Task 6)

/// Mulai mesin: swapchain di atas surface overlay + thread mesin.
/// 0 = gagal (lihat nativeEngineLastError). Window menjadi milik host.
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineStart<'local>(
    mut unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
    surface: JObject<'local>,
    seconds: jint,
    start_stamp_ns: jlong,
) -> jlong {
    unowned_env
        .with_env(|env| -> jni::errors::Result<jlong> {
            let raw_env = env.get_raw().cast::<c_void>();
            let window = unsafe {
                ffi::ANativeWindow_fromSurface(raw_env, surface.as_raw().cast::<c_void>())
            };
            if window.is_null() {
                selftest::set_last_error("ANativeWindow_fromSurface failed");
                return Ok(0);
            }
            match engine::EngineHost::new(window, seconds, start_stamp_ns) {
                Ok(host) => Ok(Box::into_raw(Box::new(host)) as *mut c_void as jlong),
                Err(e) => {
                    unsafe { ffi::ANativeWindow_release(window) };
                    selftest::set_last_error(&e);
                    Ok(0)
                }
            }
        })
        .resolve::<ThrowRuntimeExAndDefault>()
}

/// Dorong satu frame capture. 0 = diterima (referensi AHB jadi milik mesin);
/// 1 = mesin tidak berjalan (referensi dilepas); -1 = galat.
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEnginePushFrame<'local>(
    mut unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
    ctx: jlong,
    hb: JObject<'local>,
    stamp_ns: jlong,
    seq: jint,
) -> jint {
    unowned_env
        .with_env(|env| -> jni::errors::Result<jint> {
            if ctx == 0 {
                return Ok(-1);
            }
            let host = unsafe { &*(ctx as *const engine::EngineHost) };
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
            Ok(host.push_frame(ahb, stamp_ns, seq as u64) as jint)
        })
        .resolve::<ThrowRuntimeExAndDefault>()
}

/// Hentikan mesin (thread berhenti di slot berikutnya; report menjadi final).
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineStop<'local>(
    _unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
    ctx: jlong,
) {
    if ctx != 0 {
        let host = unsafe { &*(ctx as *const engine::EngineHost) };
        host.stop();
    }
}

/// Laporan mesin (state line + hitungan; format penuh datang di Task 9).
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineReport<'local>(
    mut unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
    ctx: jlong,
) -> JString<'local> {
    let msg = if ctx == 0 {
        "failed: null ctx".to_string()
    } else {
        let host = unsafe { &*(ctx as *const engine::EngineHost) };
        host.report()
    };
    unowned_env
        .with_env(move |env| -> jni::errors::Result<_> { env.new_string(&msg) })
        .resolve::<ThrowRuntimeExAndDefault>()
}

/// Lepas host mesin (panggil setelah report final; thread sudah berhenti).
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineRelease<'local>(
    _unowned_env: EnvUnowned<'local>,
    _class: JClass<'local>,
    ctx: jlong,
) {
    if ctx != 0 {
        unsafe { drop(Box::from_raw(ctx as *mut engine::EngineHost)) };
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn it_builds() {
        assert!(true);
    }
}