//! afg-engine — mesin frame generation M4 (Rust).
//!
//! Kerangka Task 2: satu entri JNI untuk membuktikan rantai build penuh
//! (cargo -> cargo-ndk -> Gradle -> jniLibs APK). Entri JNI asli datang di
//! Task 3–7 sesuai plan.

pub mod ring;

use jni::errors::ThrowRuntimeExAndDefault;
use jni::objects::{JClass, JString};
use jni::EnvUnowned;

/// Kerangka Task 2: versi pustaka engine. Diganti entri JNI nyata oleh Task 3–7.
#[no_mangle]
pub extern "system" fn Java_dev_framegen_probe_GpuBridge_nativeEngineVersion<'caller>(
    mut unowned_env: EnvUnowned<'caller>,
    _class: JClass<'caller>,
) -> JString<'caller> {
    unowned_env
        .with_env(|env| -> jni::errors::Result<_> { env.new_string("afg-engine v62-skeleton") })
        .resolve::<ThrowRuntimeExAndDefault>()
}

#[cfg(test)]
mod tests {
    #[test]
    fn it_builds() {
        assert!(true);
    }
}