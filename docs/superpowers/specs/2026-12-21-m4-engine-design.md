# Desain M4 — Mesin frame generation (engine loop)

Tanggal: 2026-12-21
Repo: framegen-probe (tahap probing; aplikasi jadi nanti di repo baru)
Dokumen terkait: `README.md`, `MILESTONES.md` (M4 + riwayat v21–v61)

## Intent dan mengapa

M0–M3 sudah membuktikan komponen-komponennya dengan angka: capture lewat Shizuku (M0),
AHB → Vulkan (M1, v50), rantai LSFG kalahkan cross-fade (M2, v53), biaya chain terukur
(M3, sebagian). v61 membuktikan capture → impor Vulkan → present ke overlay surface.
Yang belum pernah ada: **loop mesin sesungguhnya** — capture berirama, ring frame,
generasi frame di antara capture, present tertib, tanpa antrean tertinggal, di atas
aplikasi lain.

Dokumen ini merancang loop itu sebagai **modul engine mandiri** yang siap diangkat ke
repo aplikasi jadi nanti. Keputusan pengguna (chat 2026-12-21):

1. Selesaikan M4 di repo probe ini.
2. Aplikasi jadi dibangun nanti di repo baru; repo dan aplikasi probe ini hanya untuk probing.
3. Tidak ada dependensi berbayar: `Lossless.dll` keluar dari rencana; mesin memakai
   rantai LSFG buatan sendiri (sudah teruji M2/M3). FidelityFX/FSR SDK FG tidak dipakai
   sebagai mesin (lihat Approaches D).
4. Engine ditulis dalam **Rust**: aplikasi AFG jadi direncanakan berbasis Rust, jadi mesin
   M4 adalah benih produk itu — lift-and-shift menjadi menyalin, bukan menulis ulang.
   Aplikasi probe yang ada (Java + `vkbench.cpp` C++) tetap — dengan caveat: repo saat ini
   tidak bisa di-build dan harus diperbaiki dulu (lihat Fase 0).

## Tujuan

- Loop mesin: capture berirama → ring frame nyata → generasi LSFG (one level r1, 81 tap)
  → present frame nyata + frame hasil ke overlay secara tertib.
- Overlay terbukti di atas aplikasi lain (bukan hanya di atas aplikasi probe).
- Urutan frame benar: tidak ada frame mundur, tidak ada tearing, tidak ada frame tertinggal
  di antrean saat berhenti (gerbang M4, `MILESTONES.md`).
- Laporan terukur ala probe: fps tersaji, jumlah nyata/hasil/ulang/terlewat, laju capture
  vs kebutuhan, capture gap, missed vsync, kedalaman antrean, pelanggaran urutan (harus 0),
  waktu GPU p50/p95, distribusi t.
- Engine berupa unit lift-and-shift: crate Rust mandiri + shader + permukaan AIDL yang jelas.
- Regresi hijau: uji lama (AHB, quality, Vulkan report, present v61) tetap lulus —
  `vkbench.cpp` tidak disentuh, dan deklarasi JNI yang hilang dipulihkan di Fase 0.

## Non-goals

- Bukan M5: tidak ada gerbang FPS/latensi pada game nyata.
- Bukan UX produk: tetap tombol probe + laporan teks.
- Tidak ada algoritma interpolasi baru: hanya one level r1 (keputusan M2/M3); HQ full
  pyramid ditunda.
- Tidak ada portabilitas device/GPU lain, tidak ada bundling PanVK (v34: driver bawaan cukup).
- Tidak ada integrasi FidelityFX/FSR SDK FG (lihat Approaches D).
- Tidak ada dependensi `Lossless.dll` (dihapus per keputusan pengguna di atas).

## Anti-goals (gagal walau secara teknis jalan)

- Engine hanya jalan saat aplikasi probe di foreground.
- Laporan yang tidak bisa membedakan capture macet dari GPU macet (riwayat probe menuntut
  ini bisa dibedakan).
- Engine terkubur di scaffolding uji `vkbench.cpp` sehingga tidak bisa diangkat.
- Latensi capture→present tidak dilaporkan sama sekali.

## Kendala

- Device uji: Mali-G615 MC2, Android 16 (SDK 36), arm64-v8a, minSdk 34.
- Proses Shizuku user service (uid 2000 shell / 0 root); rute capture WMS hidden API;
  `CAPTURE_SCALE 0.5` → capture 360×800, keluaran 720×1600.
- Driver tidak punya `VK_KHR_present_wait` → pacing manual. Tidak punya
  `VK_EXT_robustness2` → gambar dummy 1×1 untuk null descriptor (preseden v34).
- Angka anggaran (M3/v53): chain one level r1 GPU p95 ≈ 5,14 ms @720×1600 (berayun karena
  suhu). 60 Hz = 16,67 ms/frame → longgar. 120 Hz = 8,33 ms → chain saja makan separuh;
  masih ada game. M4 tidak menuntut 120 Hz bersama game (itu M5/M6).
- Overlay: `SurfaceView` `TYPE_APPLICATION_OVERLAY` di proses app, surface dikirim ke proses
  Shizuku lewat binder; thread Canvas `OverlayManager` harus dihentikan sebelum surface
  dipakai Vulkan (preseden v57).
- Build engine menuntut toolchain Rust: stable + target `aarch64-linux-android` (cargo-ndk,
  atau `.cargo/config.toml` manual dengan clang NDK). Ini dependensi build baru untuk repo
  probe; aplikasi probe sendiri (Gradle + CMake + NDK C++) tidak berubah.
- Capture sinkron (`createSyncCaptureListener`): round trip p50 ≈ 16,6 ms (ukur v23) →
  maksimum ≈ 60 capture/detik. Rute async 2-in-flight (mekanisme v24) sudah dihapus di v45;
  menjadi jalur upgrade bila laporan menunjukkan capture kelaparan.
- Pelajaran yang harus kodifikasi (riwayat MILESTONES): slot capture macet → timeout +
  drop (v26/v27); token pacing, laju permintaan ≈ laju present (v29/v30); metrik missed
  vsync = gap > 1,5× periode (v10); codeTag + restart service saat beda (v12).

## Approaches

- **A — Perluas `nativeOverlayPresentCapture` (v61) di tempat.** Loop v61 dijadikan mesin:
  tambah pass LSFG + ring frame di fungsi yang ada. Lebih cepat jalan pertama kali, tapi
  mesin terkubur dalam `vkbench.cpp` (3.542 baris scaffolding), pacing M4 bercampur kode
  bench, dan pemisahan untuk repo baru jadi pekerjaan manual. **Ditolak.**
- **B — Modul engine baru (crate Rust).** Crate mandiri `afg-engine/` di root repo (bukan
  C++): context Vulkan sendiri via `ash`, JNI via crate `jni`, FFI NDK untuk
  `AHardwareBuffer`/`ANativeWindow`, ring capture, pipeline LSFG (SPIR-V yang sama +
  desain pass dari `Qual`), loop present + pacing manual. Menghasilkan `libafg_engine.so`
  terpisah dari pustaka vkbench. `vkbench.cpp` dan aplikasi probe tetap utuh sebagai alat
  ukur M1–M3. Permukaan AIDL baru yang kecil. **Dipilih pengguna**, dengan tambahan Rust
  (keputusan 4 di atas). Alasan: rencana repo baru (aplikasi Rust) menuntut engine berupa
  unit lift-and-shift; vkbench adalah alat yang menghasilkan bukti M1–M3 dan harus tetap
  utuh. Lapisan abstraksi yang tepat adalah `ash` (Vulkan mentah): engine butuh external
  memory AHB, fence eksplisit, dan kontrol swapchain/present yang tidak diekspos
  `wgpu`/`vulkano`.
- **C — Java mengendali loop, native per-frame stateless.** Pacing, fence, dan semaphore
  harus menyeberang JNI dua kali per frame — rapuh untuk gerbang "tidak ada frame
  tertinggal", dan proyek sudah meninggalkan loop terpisah-pisah di v45. **Ditolak.**
- **D — FidelityFX/FSR SDK Frame Generation sebagai mesin.** SDK gratis (sample MIT), tapi
  FG AMD mewajibkan motion vectors + depth + data kamera dari game itu sendiri
  (`ffxDispatchDescFrameGenerationPrepareV2`); tidak mengestimasi gerak dari frame
  tangkapan. Overlay yang menangkap game arbitrer tidak punya ketiganya; replacement
  swapchain-nya khusus DX12. Kesimpulan sama sudah tercatat di v30 README. Yang dipakai
  dari SDK ini hanya ide pacing (sudah dipinjam v30–v32). **Ditolak — tidak feasibel untuk
  capture eksternal.**
- **E — `Lossless.dll` (produk Lossless Scaling, berbayar).** Catatan M7 lama menyebut
  pengguna menyediakan DLL-nya sendiri. **Dihapus** per keputusan pengguna 2026-12-21:
  aplikasi final hanya memakai mesin buatan sendiri.

## Fase 0 — Perbaikan repo (pra-M4)

Hasil builder check, terverifikasi ulang pada commit yang ada (diff `8195334^..8195334`,
grep pemanggilan, isi wrapper/AGP): HEAD tidak bisa di-build karena dua kerusakan dari
episode "Fix" 2026-12-21:

1. **`GpuBridge.java` kehilangan deklarasi yang masih dipakai.** Commit `8195334`
   ("Fix GpuBridge", hanya menyentuh berkas itu) memotong 97 → 43 baris dan menghapus
   `ensureLoaded()` tanpa argumen, `nativeVulkanReport()`, `nativeComputeBench()`, dan
   `nativeOverlayPresentLoop()` — semuanya masih dipanggil `MainActivity` (baris 177, 178,
   192, 303, 304) dan simbol JNI-nya masih diekspor `vkbench.cpp` (baris 901, 2325, 2684;
   `nativeOverlayPresentOnce` di 2422 tanpa pemanggil Java). Hasil: error kompilasi Java.
   Versi lengkapnya ada verbatim di `8195334^`.
2. **Wrapper Gradle vs AGP tidak kompatibel.** Wrapper = Gradle 8.2; AGP 8.6.1 menuntut
   Gradle ≥ 8.7. `./gradlew` gagal sebelum kompilasi.

Arah perbaikan menunggu satu jawaban pengguna: **pulihkan** atau **pangkas**. Rekomendasi:
pulihkan, karena commit perbaikannya menyentuh satu berkas saja (MainActivity tidak ikut
dipangkas), deretan commit adalah episode perbaikan ("Fix truncated ProbeRunner" dkk.),
APK v61 di `share-site/` jelas di-build sebelum kerusakan, dan daftar regresi dokumen ini
mempertahankan "Vulkan report" + present v61.

**Jika pulihkan (fase 0):**
- Kembalikan 4 deklarasi + overload `ensureLoaded()` dari `8195334^`, disesuaikan dengan
  penamaan pustaka sekarang (`loadLibrary("vkbench")`, bukan `"probe"`).
- Naikkan wrapper Gradle ke ≥ 8.7 (8.7 = perubahan minimal untuk AGP 8.6.1; JDK 17 +
  compileSdk 34 aman).
- Betulkan rujukan `libprobe.so` → `libvkbench.so` di `MainActivity` (baris 166, 297).
- Lingkungan build disambungkan: tidak ada `local.properties`; NDK mesin 28.2 vs rujukan
  proyek 27.0.12077973 — builder memutuskan: pin NDK 27 via sdkmanager, atau adaptasi
  (detail eksekusi, bukan desain).

**Jika pangkas:** pemanggilan di `MainActivity` dipangkas, daftar regresi dikecilkan
("Vulkan report" + fallback present-loop hilang), dan dokumen ini dikoreksi karena
bertentangan dengan tujuannya sendiri.

Wrapper naik ke ≥ 8.7 dalam kedua arah — tanpa itu repo tidak bisa di-build.

## Arsitektur

### Berkas dan antarmuka

| Berkas | Perubahan |
|--------|-----------|
| `afg-engine/` (crate Rust di root repo) | BARU. Engine mandiri: `Cargo.toml` (`cdylib` + `rlib`) dan `src/` (modul vk, ring, chain, present, jni, report). Di-build menjadi `libafg_engine.so`, terpisah dari pustaka vkbench. Tidak menyentuh `vkbench.cpp`. |
| `app/src/main/cpp/shaders/` | SPIR-V warp/tiled dipakai ulang; `gen_shaders.sh` diperluas mengeluarkan `.spv` mentah di samping `lsfg_shaders.h`, agar crate Rust bisa `include_bytes!`. |
| `app/build.gradle.kts` | Task build Rust (cargo-ndk / NDK clang) sebelum `assembleDebug`; salin `libafg_engine.so` ke `jniLibs/arm64-v8a/`. `CMakeLists.txt` tetap (membangun pustaka vkbench). |
| `IProbeService.aidl` | method 8 `startEngine(Surface, int seconds, String libPath)`, 9 `stopEngine()`, 10 `engineReport()`. `runOverlayPresentCapture` (v61) tetap ada untuk regresi. |
| `ProbeService.java` | Teruskan tiga method baru ke `ProbeRunner`. |
| `ProbeRunner.java` | `CODE_TAG` → `"v62"`; `startEngine/stopEngine/engineReport`; thread capture berirama; push frame ke native. |
| `GpuBridge.java` | Deklarasi JNI engine: init/push/stop/report + `nativeEngineLastError`. Simbol JNI engine tinggal di `libafg_engine.so`; `ensureLoaded` memuat kedua pustaka. |
| `MainActivity.java` | Tombol "Run engine"; alur: izin → overlay → `startEngine` (non-blocking) → laporan saat selesai; tombol stop overlay → `stopEngine`. |
| `OverlayManager.java` | Tombol "Stop overlay" memanggil `stopEngine()` lewat callback, bukan hanya `hide()`. |

Engine hanya hidup di proses Shizuku (capture butuh uid shell/root + akses GPU). Tanpa
Shizuku: laporan galat jelas, tanpa fallback di proses app (capture tidak mungkin di sana).

### Build

- Crate `afg-engine/` di root repo: `crate-type = ["cdylib", "rlib"]`, target
  `aarch64-linux-android` lewat `cargo-ndk` (atau `.cargo/config.toml` manual dengan clang
  NDK). Versi Rust dipin di docs build.
- Task Gradle menjalankan `cargo ndk -t arm64-v8a build --release` sebelum `assembleDebug`;
  `libafg_engine.so` disalin ke `jniLibs/arm64-v8a/`.
- Tautan FFI meniru CMakeLists sekarang (`Vulkan`, `android`, `log`); tambah `nativewindow`
  bila simbol `ANativeWindow` perlu di-link eksplisit.
- Persiapan mesin (sekali): rustup + `cargo-ndk` + target `aarch64-linux-android`;
  crates.io terjangkau dari mesin build (terverifikasi builder check).
- Lingkungan build repo probe disambungkan dulu: tidak ada `local.properties`; NDK mesin
  28.2 vs rujukan proyek 27.0.12077973 (lihat Fase 0).

### Catatan Rust

- Vulkan via `ash` (Vulkan mentah 1.1 + ekstensi). `wgpu`/`vulkano` tidak dipilih: engine
  butuh external memory AHB (`VK_ANDROID_external_memory_android_hardware_buffer`), fence
  eksplisit, dan kontrol swapchain/present yang tidak diekspos abstraksi tinggi.
- Struktur NDK di-FFI langsung (`android/hardware-buffer.h`,
  `android/hardware_buffer_jni.h`, `android/native_window_jni.h`); JNI via crate `jni`.
- `AHardwareBuffer_fromHardwareBuffer` mengambil referensi; dilepas dengan
  `AHardwareBuffer_release` setelah blit/generasi selesai — aturan umur ring berlaku sama
  seperti versi C++.
- Entry point ekstensi (`vkGetAndroidHardwareBufferPropertiesANDROID` dkk.) dimuat via
  `vkGetDeviceProcAddr` bila API bertipe `ash` belum menyediakannya.

### Thread dan aliran frame (semua di proses Shizuku)

1. **Thread capture (Java).** Dipicu `startEngine`. Loop: panggil `captureOne()` dengan
   token pacing — laju permintaan ≈ kebutuhan capture (≈ setengah refresh layar untuk frame
   generation 2×, preseden v24; jangan lebih, pelajaran v25/v29). Tiap capture diberi cap `System.nanoTime()`
   + nomor urut, lalu `nativeEnginePushFrame(ctx, hb, stampNs, seq)`. Setelah push kembali
   (berhasil atau ditolak), Java menutup `HardwareBuffer` — kepemilikan pindah ke native
   (`AHardwareBuffer_acquire` di sisi native saat push). Capture yang lambat tidak
   memblokir yang lain: loop hanya berjalan sealir token; gap dicatat native. Sumber
   refresh untuk token pacing: `Display.getRefreshRate()` dibaca thread capture.
2. **Thread engine (Rust, di `libafg_engine.so`).** Miliki context Vulkan (instance/device/queue/swapchain di
   atas `ANativeWindow` dari surface overlay). Menunggu ≥ 2 frame nyata → pilih pasangan
   terbaru (A = sebelumnya, B = sekarang) → rekam pass search (tiled, ukuran 1/4, 81 tap) +
   warp (penuh) ke gambar hasil → submit dengan fence → present tertib.
3. **Scheduler present.** Frame nyata dipresent segera saat tiba (impor AHB → blit ke
   swapchain image → present). Frame hasil dari pasangan (A,B) dipresent setelah B dan
   sebelum frame nyata berikutnya. Bila generasi selesai terlambat (frame nyata berikutnya
   sudah jalan), generasi itu **dilewati** dan dihitung sebagai `skipped` — frame nyata tidak
   pernah menunggu generasi (pelajaran v26: jangan tahan pasokan). Bila tidak ada frame
   baru di saat vsync: frame nyata terakhir dipresent ulang, dihitung `ulang` (preseden
   v26). Interval present diukur native (FIFO) untuk ambang missed-vsync dan
   `interval_target` pada t.
4. **Pacing.** Swapchain FIFO memberi vsync native. Batasi in-flight dengan fence: tunggu
   fence frame N−2 sebelum submit N (maks 2 submit tertunda). Tidak ada `vkDeviceWaitIdle`
   per frame (dosa v61); idle hanya saat stop. Missed vsync = gap present > 1,5× periode
   refresh (metrik v10).

### Ring dan umur buffer

- Ring native memegang maksimal: 2 frame nyata (A, B) + 1 generasi sedang jalan + antrean
  present ≤ 2. Kepemilikan buffer: `AHardwareBuffer_acquire` saat push, `release` setelah
  blit/generasi selesai dan fence-nya lalu — native tidak pernah menahan buffer lebih lama
  dari berguna (pelajaran v10 `nativeDropImage`).
- VkImage hasil impor AHB dihancurkan per frame setelah present-nya aman (pola
  `destroyTmps` v61, tapi async dan per-frame, bukan per-run).
- Frame hasil: satu gambar storage 720×1600 yang dipakai bergantian (double buffer) untuk
  tidak pernah menimpa gambar yang masih di antrean present.

### Chain generasi

Pakai desain pass `Qual` apa adanya, plan one level r1 (`kPlans[3]`: search 1/4 radius 1,
3×3 blok = 81 tap; lalu warp penuh). Engine Rust punya salinan sendiri dari kode pass yang
dibutuhkan (`qualWrite`/`qualRecord`/barrier) — **bukan** refactor `vkbench.cpp`:
descriptor, push constant 32 byte `{fullW, fullH, gridW, gridH, t, radius, mode, taps}`,
dummy 1×1 untuk null descriptor, dan pool per set (preseden v38: satu set satu pool).

### Posisi t

`t` = rasio cap waktu capture: `clamp(Δt(A→B) / interval_target, 0.05, 0.95)`, default 0,5
bila interval tak terbaca. Capture engine berirama sehingga intervalnya seragam;
pengukuran t dari gambar (v49) butuh readback yang menghentikan pipeline — itu tetap
mekanisme quality test, bukan engine. Laporan mencetak distribusi t.

### Stop dan lifecycle

- Berhenti karena durasi habis, tombol stop overlay, atau surface hilang.
- Urutan stop: hentikan thread capture → selesaikan generasi in-flight → present frame
  terakhir yang tertib → lepas semua (fence, semaphore, swapchain, surface, window) →
  hitung "frame tertinggal di antrean" (harus 0 — gerbang M4).
- Kedalaman antrean saat stop = submit yang masih outstanding setelah semua fence
  terkuras; tidak butuh `VK_KHR_present_wait`.
- `startEngine` non-blocking (binder call panjang untuk run 30–60 dtk itu rapuh):
  `startEngine` langsung kembali, `engineReport()` polling sampai engine selesai.
- Code tag v62 + mekanisme restart v12 berlaku untuk method engine juga.

### Laporan

Teks ala probe (dipanggil `engineReport()`), berisi minimal:

- tag kode, device, rute capture, durasi, refresh aktif.
- fps tersaji; jumlah frame nyata / hasil / ulang (buffer sama) / dilewati (generasi
  terlambat); kedalaman antrean maks dan saat stop.
- laju capture vs kebutuhan; capture gap (jarak antar capture, metrik v26).
- missed vsync (% dan jumlah); pelanggaran urutan (nomor urut mundur — harus 0).
- waktu GPU per frame p50/p95 (timestamp queries, preseden v23/v35) vs anggaran periode.
- latensi capture→present p50/p95 (per jenis frame).
- distribusi t; verdict gerbang M4 (urutan OK, tidak ada antrean tertinggal, overlay jalan
  di atas aplikasi lain — konfirmasi visual pengguna dicatat manual di prosedur uji).

## Pemetaan gerbang M4

| Gerbang (MILESTONES.md) | Dibuktikan dengan |
|--------------------------|-------------------|
| Overlay tampil di atas aplikasi lain | Prosedur uji: engine jalan → pindah ke aplikasi lain (video/pemain musik/game apa pun) → overlay tetap tersaji di atasnya; laporan menunjukkan capture+present kontinu sepanjang run. |
| Urutan frame benar: tidak ada frame mundur, tidak ada tearing | Penghitung pelanggaran urutan internal engine (harus 0); present penuh-frame FIFO (tearing tidak mungkin secara mekanisme). |
| Tidak ada frame tertinggal di antrean saat game berjalan | Kedalaman antrean saat stop = 0 di laporan; kedalaman maksimum selama run dilaporkan. |

## Prosedur uji (ala probe)

1. Build `./gradlew assembleDebug`, install, jalankan Shizuku.
2. Buka FrameGenProbe → Grant Shizuku → Grant overlay permission.
3. Tekan **Run engine** (durasi default 30 dtk). Overlay muncul.
4. Pindah ke aplikasi lain yang bergerak (video, game, atau feed). Jangan berhenti.
5. Tekan **Stop overlay** (atau tunggu durasi habis), kembali ke probe, baca laporan.
6. Regresi: **Run all tests** tetap lulus (vkbench tidak berubah).

## Risiko

1. **Capture dan present berebut GPU yang sama** (risiko terbuka #4 MILESTONES). Capture
   SurfaceFlinger juga memakai GPU. Laporan memisahkan waktu GPU engine dari gap capture;
   angka ini yang menjadi masukan M5.
2. **Suhu mengayunkan angka** (preseden M3). Dua run berturut wajib untuk verdict.
3. **Capture di atas aplikasi lain belum teruji** (selama ini layar aplikasi probe sendiri).
   Capture mengambil seluruh display, jadi seharusnya jalan; uji M4 yang membuktikannya.
4. **Capture kelaparan di 120 Hz**: round trip sinkron ≈ 60/detik pas-pasan untuk kebutuhan
   60 capture/dtk. Mitigasi: laporan menandainya; upgrade yang sudah dikenal = rute async
   2-in-flight (mekanisme v24) — di luar cakupan M4 kecuali uji menunjukkan perlu.
5. **Surface hilang mendadak** (overlay ditutup dari sistem): engine harus berhenti bersih,
   bukan crash; jalur stop menangani surface loss sebagai alasan stop.
6. **Toolchain Rust baru di build probe.** Mitigasi: versi Rust dipin; `cargo-ndk` jalur
   standar. Kalau buntu, fallback sementara = engine C++ dengan desain yang sama (hanya
   bahasa yang berubah) — rencana repo Rust tetap jalan setelahnya.

## Asumsi yang perlu dikonfirmasi pengguna

1. **Keputusan shader**: `lsfg_tiled.comp`/`lsfg_warp.comp` dianggap kode milik proyek
   (ditulis untuk probe ini, ter-embed oleh `gen_shaders.sh`), bukan salinan dari lsfg-vk
   atau lsfg-mali yang berlisensi GPL. Builder check menemukan bukti pendukung: kedua
   shader tanpa header lisensi/attribusi, dan komentar versinya melacak sejarah v36–v48
   proyek ini sendiri. Tidak memblokir M4; kalau ternyata ada yang diadaptasi dari sumber
   GPL, lisensi repo aplikasi jadi nanti ikut terikat — konfirmasi ulang saat repo baru
   dibuat.
2. **"Aplikasi lain" untuk uji M4 = aplikasi apa pun yang bergerak** (video/player/game);
   game nyata + gerbang FPS/latensi tetap M5.
3. Commit dokumen ini memakai identitas git lokal placeholder; silakan amend kalau mau
   identitas lain.

## Yang diserahkan ke builder

- Integrasi build Gradle–cargo persis dan layout modul crate (`vk.rs`, `ring.rs`,
  `chain.rs`, `present.rs`, `jni.rs`, `report.rs`).
- Penamaan pustaka native (`libprobe.so` vs `libvkbench.so`) sudah dipindah ke Fase 0;
  engine konsisten memuat `libafg_engine.so` di build dan runtime.
- Ukuran ring persis dan parameter pacing (token, ambang clamp).
- Detail signature JNI push dan matriks penanganan galat (capture gagal, impor gagal,
  submit gagal, surface loss).
- Apakah rute async 2-in-flight dibawa sekarang atau nanti (keputusan sementara di sini:
  nanti, dipicu laporan).
- Strategi command buffer (satu cb per submit vs pool) dan reuse descriptor.
- Redaksi laporan persis.