plugins {
    id("com.android.application")
}

android {
    namespace = "dev.framegen.probe"
    compileSdk = 34
    ndkVersion = "28.2.13676358"

    defaultConfig {
        applicationId = "dev.framegen.probe"
        minSdk = 34
        targetSdk = 34
        versionCode = 61
        versionName = "0.61.0"
        ndk {
            abiFilters += "arm64-v8a"
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro")
        }
    }

    buildFeatures {
        // IProbeService.aidl must generate its stubs; AGP 8 does not enable this by default.
        aidl = true
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    // Engine Rust (Task 2+): libafg_engine.so dibangunkan cargo-ndk, hasilnya di
    // afg-engine/jniLibs/<abi>/ dan dipackaging sebagai jniLibs aplikasi.
    sourceSets["main"].jniLibs.srcDir(rootProject.projectDir.resolve("afg-engine/jniLibs"))
}

// Bangun engine Rust untuk arm64-v8a, API 34 (= minSdk aplikasi; sysroot NDK r28
// baru punya libnativewindow.so penuh di API >= 26). ANDROID_NDK_HOME harus di-set
// di lingkungan (mesin ini: /opt/android-sdk/ndk/28.2.13676358).
val buildRustEngine by tasks.registering(Exec::class) {
    val rustHome = System.getenv("CARGO_HOME") ?: "${System.getProperty("user.home")}/.cargo"
    environment("PATH", "${rustHome}/bin:" + System.getenv("PATH"))
    System.getenv("ANDROID_NDK_HOME")?.let { environment("ANDROID_NDK_HOME", it) }
    workingDir(rootProject.projectDir.resolve("afg-engine"))
    commandLine(
        "${rustHome}/bin/cargo", "ndk", "-t", "arm64-v8a", "-P", "34",
        "-o", rootProject.projectDir.resolve("afg-engine/jniLibs").toString(),
        "build", "--release",
    )
}

// preBuild = hook AGP yang selalu ada dan jalan sebelum task packaging apa pun.
tasks.named("preBuild") { dependsOn(buildRustEngine) }

dependencies {
    implementation("dev.rikka.shizuku:api:13.1.5")
    implementation("dev.rikka.shizuku:provider:13.1.5")
}
