fn main() {
    // Pustaka NDK hanya ada untuk target Android; test host (linux-gnu) tidak
    // menautkannya. AHardwareBuffer/ANativeWindow (android, nativewindow),
    // loader Vulkan, dan log Android.
    let target = std::env::var("TARGET").unwrap_or_default();
    if target.contains("android") {
        println!("cargo:rustc-link-lib=android");
        println!("cargo:rustc-link-lib=nativewindow");
        println!("cargo:rustc-link-lib=vulkan");
        println!("cargo:rustc-link-lib=log");
    }
}