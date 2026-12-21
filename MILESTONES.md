# Milestone FrameGen

Tujuan akhir: aplikasi frame generation untuk game lain, berjalan di Mali-G615 MC2, tanpa
MediaProjection. Capture lewat Shizuku, frame tengah dibuat di GPU, lalu disajikan sebagai overlay.

Setiap milestone punya gerbang. Milestone berikutnya tidak dimulai sebelum gerbang sebelumnya lulus
dengan angka dari laporan, bukan dugaan.

## Ringkasan

| # | Milestone | Status | Bukti |
|---|-----------|--------|-------|
| M0 | Capture lewat Shizuku terbukti | Selesai | v13: 195 capture/detik, rute WMS |
| M1 | GPU membaca buffer capture | Lulus di v50 | v50: 20/20 cocok sebelum dan sesudah lock; baca stride cocok dengan GPU; rect diabaikan (dicatat) |
| M2 | Frame tengah lebih baik dari cross-fade | Lulus di v53 | full pyramid -58% (v53); one level r1 -19%; scene motion 0,0277 > 0,02; dua run (v52 -64%, v53 -19%) |
| M3 | Biaya chain muat anggaran | Sebagian | v53: one level r1 GPU p95 5,14 ms (720); bench 360 p95 3,60 ms; target 4 ms belum tercapai |
| M4 | Mesin present dan overlay | Berjalan (v60) | Present satu frame lulus v57 (720x1499, biru); loop 5 detik v58/v59 (303 frame/5 dtk); v60 mengganti warna uji dengan frame generation one level r1 ke swapchain; capture loop belum |
| M5 | Uji pada game nyata | Belum | — |
| M6 | Siap pakai sehari-hari | Belum | — |
| M7 | Rilis | Belum | — |

## M0 — Capture lewat Shizuku terbukti

Pertanyaan: apakah `ScreenCapture`/SurfaceFlinger lewat Shizuku memberi buffer pada laju layar?

Gerbang:
- Rute capture ditemukan dan stabil di Android 16.
- Laju capture ≥ 60 frame/detik dengan 1 permintaan berjalan.
- Buffer datang sebagai `AHardwareBuffer` `R8G8B8A8_UNORM`.

Status: **selesai.** Rute `WindowManagerService.captureDisplay(CaptureArgs, ScreenCaptureListener)`
bekerja. Rute `getInternalDisplayToken` hilang di Android 16. Buffer 360×800, impor 0,33 ms.

## M1 — GPU membaca buffer capture

Pertanyaan: apakah gambar yang dibaca GPU sama dengan isi buffer asli?

Gerbang:
- 20 dari 20 frame cocok di empat titik, sebelum dan sesudah lock CPU.
- Perilaku lock CPU diketahui pasti. Bila lock mengabaikan rect, itu dicatat dan dipakai jalur lain.

Status: **lulus di v50.** v42 dan v44 lulus 20/20, tetapi di layar abu-abu seragam, jadi kesalahan
baca tidak terlihat. v47 gagal 0/20 di layar berpola. v48 melaporkan apakah lock menghormati rect.
Dari laporan v50: baca dengan stride (368) cocok persis dengan GPU (0,239 atas, 0,188 bawah),
20/20 frame cocok sebelum dan sesudah lock. Lock rect 1×1 diabaikan (keempat lock memberi pointer
sama) — dicatat, jalur baca dipindah ke stride penuh. AHB import PASS. Gerbang M1 terpenuhi.

## M2 — Frame tengah lebih baik dari cross-fade

Pertanyaan: apakah pencarian gerak menghasilkan frame tengah yang lebih dekat ke frame asli
daripada campuran biasa?

Gerbang:
- Adegan bergerak: `scene motion` di atas 0,02.
- Minimal satu chain punya error di bawah cross-fade, lebih dari 10%.
- Hasil itu bertahan di dua run berturut-turut.

Status: **lulus di v53.** v48: cheap -11%, one level -53%, full pyramid -62%.
v51 (full pyramid benar-benar dijalankan): one level 1/4 r2 -44% (error 0,0012), full pyramid
-19% (0,0018), cheap pyramid +13% dan coarse+refine +11% (lebih buruk dari cross-fade).
v52: scene motion 0,0221 (> 0,02, gerbang lulus), one level 1/4 r2 -64% (error 0,0018),
full pyramid -57% (0,0021), cheap pyramid -8% (0,0046), coarse+refine -10% (0,0045).
v53: scene motion 0,0277 (> 0,02, gerbang lulus), one level 1/4 r1 -19% (error 0,0065),
full pyramid -58% (0,0034), cheap -12% (0,0071), coarse+refine -15% (0,0069).
Klaim v49 full pyramid 0,0000 (-100%) ternyata palsu: loop `plan < 4` tidak pernah menjalankan plan 4.
Chain yang dipilih: satu level 1/4 r1 (81 tap) untuk M4 (lebih murah), full pyramid (441+81 tap)
untuk HQ. Posisi `t` diukur dari gambar (mean 0,35, rentang 0,05..0,95), karena tiga capture tidak
berjarak waktu sama. Tiga run berturut (v51 -44%, v52 -64%, v53 -19%) keduanya di atas 10% untuk
satu level; full pyramid -58% di v53. Gerbang M2 terpenuhi.

Catatan: `t` bervariasi besar. Beberapa kelompok hampir degeneratif (t mendekati 0 atau 1). Untuk
mesin nyata, capture harus dijadwalkan dengan irama, bukan tiga panggilan berurutan.

## M3 — Biaya chain muat anggaran

Pertanyaan: berapa biaya satu frame tengah pada ukuran nyata, 360×800 masuk dan 720×1600 keluar?

Gerbang:
- Chain terpilih ≤ 4 ms p95. Sisa 4,33 ms dari anggaran 120 Hz harus tetap untuk game.
- Biaya diukur pada buffer capture asli, bukan buffer buatan.
- Biaya stabil: dua kali ukur dalam satu run, selisih di bawah 20%.

Status: **sebagian.** v53 percobaan pengurangan tap (r2 -> r1) tetap gagal:
- 360×800 (Latency): one level p95 mean 3,60 ms (3,80 + 3,40); cheap 4,19/4,18.
- 720×1600 (Balance): one level p95 mean 6,10 ms (5,74 + 6,47); cheap 7,94/6,52.
- 1080×2400 (HQ): one level p95 mean 10,66 ms; cheap 14,89/9,47.
Quality cost (GPU p95, masukan 720×1600): cross-fade 2,99, cheap 5,89, one level r1 5,14,
full pyramid 8,13 ms.
Target 4 ms belum tercapai. Satu level r1 (81 tap) turun dari 7,94 ms (r2) ke 5,14 ms, tetapi masih
> 4 ms. Cross-fade saja 2,99 ms (< 4 ms) tetapi kualitas -0%. Per aturan, lanjut M4 dengan chain
satu level. Angka bervariasi antar run karena suhu.

## Tier kualitas (diukur v52)

Tiga preset untuk mesin nyata, dipilih pengguna sesuai kebutuhan. Angka dari v52.

- **Latency** (resolusi rendah, latensi rendah): keluaran 360×800 (tanpa upscale), chain cross-fade
  atau cheap pyramid. Bench 360×800: cheap chain p95 mean 3,86 ms (submit-to-fence). Quality GPU p95
  cheap 6,00 ms di 720; di 360 diperkirakan lebih rendah. Target GPU p95 ≤ 3 ms belum terukur.
  Untuk game cepat dan hemat baterai.
- **Balance** (bawaan): keluaran 720×1600, chain one level 1/4 r2 (225 tap). Bench 720×1600: one level
  chain p95 mean 6,27 ms. Quality GPU p95 one level 7,94 ms. Default.
- **HQ** (resolusi tinggi, latensi tinggi): keluaran 1080×2400, chain full pyramid (441+81 tap).
  Bench 1080×2400: full pyramid tidak diukur langsung (hanya cheap/one level); cheap p95 mean 10,32 ms,
  one level 12,00 ms. Quality GPU p95 full pyramid 7,98 ms di 720. Semua chain muat 60 Hz saja.
  Untuk adegan lambat.

Catatan: full pyramid belum diukur di 1080×2400; bench hanya menjalankan cheap dan one level.
Tier Latency target GPU p95 ≤ 3 ms belum terukur secara murni.

## M4 — Mesin present dan overlay

Pertanyaan: bisakah frame hasil disajikan di atas game lain tanpa mengganggu game?

Rencana:
- Impor `AHardwareBuffer` game langsung ke `VkImage`, tanpa salin.
- Compute: cari gerak, warp, tulis ke gambar keluaran.
- Present ke `SurfaceView` overlay `SYSTEM_ALERT_WINDOW` milik proses Shizuku.
- Pacing dengan timeline semaphore. Driver ini tidak punya `VK_KHR_present_wait`, jadi urutan frame
  dijaga dengan semaphore dan penghitung frame sendiri.

Gerbang:
- Overlay tampil di atas aplikasi lain.
- Urutan frame benar: tidak ada frame mundur, tidak ada tearing.
- Tidak ada frame tertinggal di antrean saat game berjalan.

## M5 — Uji pada game nyata

Pertanyaan: apakah ini berguna saat dipakai?

Gerbang:
- Satu game 2D dan satu game 3D berjalan dengan frame generation aktif.
- Laju frame naik atau tetap, tidak turun.
- Latensi masukan tidak bertambah lebih dari satu periode refresh.
- Tidak ada crash atau gambar rusak selama 10 menit.

## M6 — Siap pakai sehari-hari

Gerbang:
- Tombol hidup/mati dan pengaturan kekuatan interpolasi.
- Penanganan Shizuku mati atau dicabut tanpa crash.
- Panas dan baterai diukur: suhu dan pemakaian daya selama 10 menit.
- Pesan galat jelas untuk pengguna, bukan hanya untuk penguji.
- Tetap `minSdk 34`, arm64-v8a, tanpa MediaProjection.

## M7 — Rilis

Gerbang:
- APK bertanda tangan, bukan debug.
- README berisi cara pasang, cara pakai, dan batas yang diketahui.
- Halaman unduh dengan satu versi saja.
- Catatan: `Lossless.dll` tidak didistribusikan. Pengguna menyediakannya sendiri.

## Hasil v54–v59 (M4)

- v54: overlay izin, jendela sistem SurfaceView, thread frame buatan; probe tetap konsisten (quality one level -19%, full pyramid -58%, scene motion 0,0252); bench 360 one level p95 mean 3,76; 720 7,93; 1080 15,46; AHB PASS.
- v55: overlay utama `FLAG_NOT_TOUCHABLE` + jendela kecil tombol Stop; tombol app sinkron.
- v56: present test native satu frame (biru) ke Surface; tombol Present test.
- v57: Canvas thread dihentikan sebelum present; satu frame lulus (720x1499, biru).
- v58: present loop 5 detik dengan pacing via fence; warna berubah tiap frame.
- v59: fence awal signalled; loop lulus (720x1499, 303 frame dalam 5 detik).
- v60: warna uji diganti dengan frame generation one level r1 ke swapchain (search 1/4 r1 + warp, blit ke Surface).
- v61: tombol Present test mencoba jalur baru capture Shizuku -> impor AHB ke Vulkan -> saji ke overlay; jika gagal, kembali ke present loop v60. Frame generation antar capture belum.

## Risiko yang masih terbuka

1. **Lock CPU AHB.** Terjawab di v50: rect diabaikan; pembanding CPU pakai baca stride penuh. M1 lulus.
2. **Anggaran waktu.** Chain saat ini 5–6 ms p95. Target 4 ms belum tercapai. Angka bisa berubah
   karena suhu; perlu ukur berulang.
3. **Tanpa `VK_KHR_present_wait`.** Pacing present harus dibuat manual. Ini menambah kerja di M4.
4. **Capture dan game berebut GPU.** Capture SurfaceFlinger memakai GPU juga. Belum diukur saat game
   berjalan.
5. **Android 16 saja.** Semua angka dari satu perangkat dan satu versi Android. Portabilitas belum
   diuji.

## Di mana kita sekarang

Kita di M3, lalu lanjut M4. M1 lulus di v50 (dikonfirmasi v51/v52/v53). M2 lulus di v53.
v53 selesai diuji: bench di tiga resolusi, quality valid (scene motion 0,0277), AHB PASS.
Pengurangan tap (r2 -> r1) tidak mencapai 4 ms (GPU p95 5,14 ms di 720). Lanjut M4 dengan chain
satu level (r1, 81 tap) per keputusan pengguna.

Hasil v52 (semua 5 berkas diterima):
- AHB (M1): dikonfirmasi — stride 368 cocok dengan GPU, rect diabaikan, 20/20, PASS.
- Kualitas: one level 1/4 r2 -64% (terbaik, error 0,0018), full pyramid -57% (0,0021),
  cheap -8% (0,0046), coarse+refine -10% (0,0045). Cross-fade 0,0050.
  Scene motion: 0,0221 (> 0,02, gerbang lulus). t mean 0,64 (0,05..0,95).
- Biaya quality (GPU p95, 720×1600): cross-fade 2,97, cheap 6,00, one level 7,94, full pyramid 7,98 ms.
- Bench: 360×800 cheap p95 mean 3,86 ms; 720×1600 one level p95 mean 6,27 ms; 1080×2400 cheap p95 mean 10,32 ms.
- VERDICT: one level 1/4 r2 (225 tap) mengalahkan cross-fade lebih dari 10% (dua run berturut).

Hasil v53 (semua 5 berkas diterima):
- AHB (M1): dikonfirmasi — stride 368 cocok dengan GPU, rect diabaikan, 20/20, PASS.
- Kualitas: one level 1/4 r1 -19% (error 0,0065), full pyramid -58% (0,0034), cheap -12% (0,0071),
  coarse+refine -15% (0,0069). Cross-fade 0,0081.
  Scene motion: 0,0277 (> 0,02, gerbang lulus). t mean 0,35 (0,05..0,95).
- Biaya quality (GPU p95, 720×1600): cross-fade 2,99, cheap 5,89, one level r1 5,14, full pyramid 8,13 ms.
- Bench: 360×800 one level p95 mean 3,60 ms; 720×1600 one level p95 mean 6,10 ms; 1080×2400 one level p95 mean 10,66 ms.
- VERDICT: full pyramid mengalahkan cross-fade > 10%; satu level r1 -19%.
- M3: gagal mencapai 4 ms; lanjut M4 dengan chain satu level.

Hasil v51 (semua 5 berkas diterima):
- AHB (M1): dikonfirmasi v50 — baca stride cocok dengan GPU, rect diabaikan, 20/20, PASS.
- Kualitas: one level 1/4 r2 -44% (terbaik), full pyramid -19%, cheap +13%, coarse+refine +11%.
  Klaim v49 full pyramid 0,0000 terbukti palsu (loop tidak pernah jalan).
- Scene motion: 0,0157 (di bawah gerbang 0,02; v48 lulus dengan 0,0207).
- Biaya (GPU p95): cross-fade 2,93, cheap 5,70, one level 7,04, full pyramid 7,28 ms. Target 4 ms belum tercapai.
- Bench: chain muat 120 Hz sendiri (p95 7,14–7,76 ms) tetapi tidak menyisakan waktu untuk game.
- VERDICT: one level 1/4 r2 (225 tap) mengalahkan cross-fade lebih dari 10%.

Hasil v49:
- AHB: lock CPU menghormati rect (empat pointer berbeda), tetapi CPU membaca 0,188 di semua titik
  sementara GPU membaca 0,239 di atas. Uji AHB masih FAIL. Uji kualitas (full pyramid error 0,0000)
  membuktikan GPU tetap membaca buffer dengan benar.
- Kualitas: full pyramid (441+81 tap) error 0,0000 (-100% vs cross-fade) — TERBUKTI PALSU di v51
  (loop `plan < 4` tidak pernah menjalankan plan 4), one level (225 tap) 0,0007 (-59%),
  cheap pyramid (49+9 tap) 0,0018 (-0%). Gerak adegan 0,0102, t mean 0,59.
- Biaya: cheap pyramid wall p95 4,34 ms (GPU 2,93 ms). Biaya plan lain tidak terbaca karena bug
  salin (hanya 8 dari 20 angka). v50 memperbaiki ini.
- Bench: semua chain muat 120 Hz sendiri (p95 7,04–7,89 ms), tetapi target 4 ms belum tercapai.
