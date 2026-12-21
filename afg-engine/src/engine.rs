//! Loop mesin M4 (Task 6): capture berirama -> ring -> rantai LSFG -> present
//! tertib ke overlay. Satu konteks Vulkan (milik `Chain`) untuk impor AHB,
//! compute, dan swapchain. Thread mesin memacing dirinya lewat acquire swapchain
//! FIFO; thread capture Java mendorong frame lewat `EngineHost::push_frame`
//! (JNI, Task 7).
//!
//! Kebijakan per slot vsync:
//! 1. Generasi: bila pasangan tersedia dan slot generasi bebas -> impor A+B,
//!    generate_pair (blocking), present hasil bila masih relevan (B lebih baru
//!    belum datang); kalau tidak relevan -> skipped.
//! 2. Frame nyata baru: impor + blit + present (segera; tidak pernah menunggu
//!    generasi — pelajaran v26).
//! 3. Tidak ada yang baru: present ulang frame nyata terakhir (`ulang`).
//!
//! In-flight submit dibatasi 2 slot fence; tanpa vkDeviceWaitIdle per frame.
//! Fence slot di-reset sebelum submit ulang; wait timeout = berhenti bersih.
//! Command buffer per slot present (tidak pernah me-reset cb submit pending).
//! Entry point surface/swapchain dimuat manual via proc addr: modul extensions
//! ash 0.38 privat.
//!
//! **Kepemilikan referensi AHB** (review C1): ring memiliki referensi frame
//! a/b; tidak ada konsumen yang melepas di jalur impor/generasi. Frame
//! ter-evict masuk `retired` dan hanya thread engine yang melepas (setelah
//! generasi terkait selesai) atau saat `finish()` menguras ring. Gambar
//! keluaran chain double buffer; impor nyata lama dihancurkan dua generasi
//! kemudian (fence slot menjamin pembacaannya selesai).

use std::ffi::{c_void, CStr};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use ash::vk;

use crate::ahb::{self, ImportedAhb};
use crate::chain::Chain;
use crate::ffi;
use crate::ring::{missed_vsync, FrameRing, PresentQueue};
use crate::scheduler::GenSlot;
use crate::vk::VkContext;

const DEFAULT_INTERVAL_NS: i64 = 16_666_667; // 60 Hz sampai terkalibrasi.

// ---- Entry point ekstensi (device/instance proc addr) ----

type FnSurfaceSupport =
    unsafe extern "system" fn(vk::PhysicalDevice, u32, vk::SurfaceKHR) -> u32;
type FnSurfaceFormats = unsafe extern "system" fn(
    vk::PhysicalDevice,
    vk::SurfaceKHR,
    *mut u32,
    *mut vk::SurfaceFormatKHR,
) -> vk::Result;
type FnSurfaceCaps =
    unsafe extern "system" fn(vk::PhysicalDevice, vk::SurfaceKHR, *mut vk::SurfaceCapabilitiesKHR) -> vk::Result;
type FnCreateSwapchain = unsafe extern "system" fn(
    vk::Device,
    *const vk::SwapchainCreateInfoKHR,
    *const c_void,
    *mut vk::SwapchainKHR,
) -> vk::Result;
type FnSwapchainImages =
    unsafe extern "system" fn(vk::Device, vk::SwapchainKHR, *mut u32, *mut vk::Image) -> vk::Result;
type FnAcquireImage = unsafe extern "system" fn(
    vk::Device,
    vk::SwapchainKHR,
    u64,
    vk::Semaphore,
    vk::Fence,
    *mut u32,
) -> vk::Result;
type FnPresent =
    unsafe extern "system" fn(vk::Device, *const vk::PresentInfoKHR) -> vk::Result;
type FnDestroySwapchain =
    unsafe extern "system" fn(vk::Device, vk::SwapchainKHR, *const c_void);
type FnDestroySurface =
    unsafe extern "system" fn(vk::Instance, vk::SurfaceKHR, *const c_void);

#[repr(C)]
struct AndroidSurfaceCreateInfo {
    s_type: u32,
    p_next: *const c_void,
    window: *mut c_void,
    flags: u32,
}

/// Proc addr device (ekstensi swapchain). Transmute ke tipe konkret terjadi di
/// pemanggil — transmute generik tidak bisa terbukti sama ukurannya.
fn dev_proc(ctx: &VkContext, name: &CStr) -> Result<vk::PFN_vkVoidFunction, String> {
    let p = unsafe { ctx.instance.get_device_proc_addr(ctx.device.handle(), name.as_ptr()) };
    match p {
        Some(_) => Ok(p),
        None => Err(format!("{name:?} missing (device ext?)")),
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum Phase {
    Running,
    Done,
    Failed,
}

/// State bersama thread JNI dan thread mesin.
pub struct EngineState {
    pub phase: Phase,
    pub reason: String,
    pub ring: FrameRing,
    pub presented_real: u64,
    pub presented_gen: u64,
    pub presented_repeat: u64,
    pub skipped_gen: u64,
    pub gen_wall_us: Vec<i64>,
    pub latency_real_us: Vec<i64>,
    pub latency_gen_us: Vec<i64>,
    pub t_samples: Vec<f32>,
    pub missed: u64,
    pub period_ns: i64,
    pub depth_max: i64,
    pub depth_at_stop: i64,
    pub elapsed_s: f64,
    pub duration_s: f64,
}

impl EngineState {
    fn new() -> Self {
        Self {
            phase: Phase::Running,
            reason: String::new(),
            ring: FrameRing::new(DEFAULT_INTERVAL_NS),
            presented_real: 0,
            presented_gen: 0,
            presented_repeat: 0,
            skipped_gen: 0,
            gen_wall_us: Vec::new(),
            latency_real_us: Vec::new(),
            latency_gen_us: Vec::new(),
            t_samples: Vec::new(),
            missed: 0,
            period_ns: 0,
            depth_max: 0,
            depth_at_stop: 0,
            elapsed_s: 0.0,
            duration_s: 0.0,
        }
    }
}

/// Sumber gambar untuk blit present.
#[derive(Copy, Clone)]
enum SrcKind {
    /// Impor baru (UNDEFINED -> TRANSFER_SRC).
    FreshImported,
    /// Keluaran chain (GENERAL -> TRANSFER_SRC, lalu kembali GENERAL).
    Generated,
    /// Frame nyata terakhir (sudah TRANSFER_SRC_OPTIMAL).
    Repeated,
}

struct EngineVk {
    chain: Chain,
    surface: vk::SurfaceKHR,
    swapchain: vk::SwapchainKHR,
    images: Vec<vk::Image>,
    extent: vk::Extent2D,
    img_sems: Vec<vk::Semaphore>,
    ren_sems: Vec<vk::Semaphore>,
    fences: Vec<vk::Fence>,
    /// Command buffer per slot present: reset/record hanya pada slot sendiri,
    /// sehingga tidak pernah menimpa cb submit slot lain yang masih pending.
    cbs: [vk::CommandBuffer; 2],
    slot: usize,
    /// Slot ini pernah di-submit (wait fence dilewati pada pemakaian pertama).
    slot_submitted: [bool; 2],
    /// Submit slot ini masih in-flight (fence belum di-wait sejak submit).
    slot_in_flight: [bool; 2],
    present_queue: PresentQueue,
    gen_slot: GenSlot,
    last_real_import: Option<ImportedAhb>,
    /// Impor nyata sebelumnya: dihancurkan saat penggantian kedua (barunya),
    /// setelah fence slot pembacanya pasti lewat (rotasi slot bergantian).
    prev_real_import: Option<ImportedAhb>,
    /// Giliran gambar keluaran chain (double buffer).
    out_idx: usize,
    /// Frame nyata pernah dipresent? Frame pertama diterima tanpa syarat seq
    /// (seq capture bisa mulai dari 0; `last_real_seq` awal juga 0).
    real_seen: bool,
    last_real_seq: u64,
    real_w: i32,
    real_h: i32,
    last_acquire: Option<Instant>,
    period_ns: i64,
    period_samples: Vec<i64>,
    gen_wall: Vec<i64>,
    f_acquire_image: FnAcquireImage,
    f_present: FnPresent,
    f_destroy_swapchain: FnDestroySwapchain,
    f_destroy_surface: FnDestroySurface,
}

/// Host yang dilihat JNI: flag stop, state bersama, handle thread, kepemilikan window.
pub struct EngineHost {
    stop: Arc<AtomicBool>,
    state: Arc<Mutex<EngineState>>,
    join: Option<std::thread::JoinHandle<()>>,
    window: *mut ffi::ANativeWindow,
}

unsafe impl Send for EngineHost {}
unsafe impl Sync for EngineHost {}

impl EngineHost {
    /// Bangun mesin: konteks chain 720x1600 + swapchain di atas window, lalu
    /// jalankan thread mesin. Window menjadi milik host (dilepas saat drop).
    /// j0_ns = System.nanoTime() Java yang diambil tepat sebelum panggilan
    /// JNI; r0 = Instant::now() di sini — keduanya jangkar clock sama
    /// (CLOCK_MONOTONIC), dipakai memetakan stamp capture ke domain Rust.
    pub fn new(window: *mut ffi::ANativeWindow, seconds: i32, j0_ns: i64) -> Result<Self, String> {
        let r0 = Instant::now();
        let (w, h) = unsafe {
            (ffi::ANativeWindow_getWidth(window).max(1) as u32,
             ffi::ANativeWindow_getHeight(window).max(1) as u32)
        };
        let vk = EngineVk::new(window, w, h)?;
        let duration = Duration::from_secs(seconds.max(1) as u64);
        let stop = Arc::new(AtomicBool::new(false));
        let state = Arc::new(Mutex::new(EngineState::new()));
        state.lock().unwrap().duration_s = duration.as_secs_f64();
        let join = std::thread::Builder::new()
            .name("afg-engine".into())
            .spawn({
                let stop = stop.clone();
                let state = state.clone();
                move || engine_loop(vk, state, stop, duration, r0, j0_ns)
            })
            .map_err(|e| format!("spawn engine thread failed: {e}"))?;
        Ok(Self {
            stop,
            state,
            join: Some(join),
            window,
        })
    }

    /// Dorong satu frame capture. 0 = diterima (referensi AHB jadi milik
    /// mesin); 1 = mesin tidak berjalan (referensi dilepas di sini).
    pub fn push_frame(&self, ahb: *mut ffi::AHardwareBuffer, stamp_ns: i64, seq: u64) -> i32 {
        let mut st = match self.state.lock() {
            Ok(g) => g,
            Err(_) => {
                unsafe { ffi::AHardwareBuffer_release(ahb) };
                return -1;
            }
        };
        if st.phase != Phase::Running {
            drop(st);
            unsafe { ffi::AHardwareBuffer_release(ahb) };
            return 1;
        }
        st.ring.push(ahb as u64, stamp_ns, seq);
        // Kalibrasi sekali: interval target = rata-rata gap capture pertama.
        if st.ring.captured >= 3
            && st.ring.interval_target_ns == DEFAULT_INTERVAL_NS
            && st.ring.gap_count > 0
        {
            let avg = st.ring.gap_sum_ns / st.ring.gap_count as i64;
            if avg > 4_000_000 && avg < 50_000_000 {
                st.ring.interval_target_ns = avg;
            }
        }
        0
    }

    pub fn stop(&self) {
        self.stop.store(true, Ordering::SeqCst);
    }

    /// Laporan lengkap lewat peredang murni (Task 9).
    pub fn report(&self) -> String {
        let st = match self.state.lock() {
            Ok(g) => g,
            Err(_) => return "report: state lock failed\n".to_string(),
        };
        let phase = match st.phase {
            Phase::Running => "running",
            Phase::Done => "done",
            Phase::Failed => "failed",
        };
        crate::report::format_report(&crate::report::ReportStats {
            phase,
            reason: st.reason.clone(),
            duration_s: st.elapsed_s,
            presented_real: st.presented_real,
            presented_gen: st.presented_gen,
            presented_repeat: st.presented_repeat,
            skipped_gen: st.skipped_gen,
            captured: st.ring.captured,
            violations: st.ring.violations,
            capture_repeats: st.ring.repeats,
            gap_count: st.ring.gap_count,
            gap_max_ms: st.ring.gap_max_ns as f64 / 1e6,
            period_ns: st.period_ns,
            missed: st.missed,
            depth_max: st.depth_max,
            depth_at_stop: st.depth_at_stop,
            gen_wall_us: st.gen_wall_us.clone(),
            latency_real_us: st.latency_real_us.clone(),
            latency_gen_us: st.latency_gen_us.clone(),
            t_samples: st.t_samples.clone(),
        })
    }
}

impl Drop for EngineHost {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::SeqCst);
        if let Some(h) = self.join.take() {
            let _ = h.join();
        }
        if !self.window.is_null() {
            unsafe { ffi::ANativeWindow_release(self.window) };
        }
    }
}

// ---------------------------------------------------------------- Vulkan setup

impl EngineVk {
    fn new(window: *mut ffi::ANativeWindow, w: u32, h: u32) -> Result<Self, String> {
        let chain = Chain::new(720, 1600)?;
        unsafe {
            let ctx = &chain.ctx;

            // VkSurfaceKHR dari ANativeWindow (VK_KHR_android_surface).
            type FnCreateAndroidSurface = unsafe extern "system" fn(
                *const AndroidSurfaceCreateInfo,
                *const c_void,
                *mut vk::SurfaceKHR,
            ) -> vk::Result;
            let pfn = ctx
                .entry
                .get_instance_proc_addr(
                    ctx.instance.handle(),
                    c"vkCreateAndroidSurfaceKHR".as_ptr(),
                )
                .ok_or_else(|| "vkCreateAndroidSurfaceKHR missing".to_string())?;
            let create_android_surface: FnCreateAndroidSurface = std::mem::transmute(pfn);
            let mut sci = AndroidSurfaceCreateInfo {
                s_type: vk::StructureType::ANDROID_SURFACE_CREATE_INFO_KHR.as_raw() as u32,
                p_next: std::ptr::null(),
                window: window.cast::<c_void>(),
                flags: 0,
            };
            let mut surface = vk::SurfaceKHR::null();
            let r = create_android_surface(&mut sci, std::ptr::null(), &mut surface);
            if r != vk::Result::SUCCESS {
                return Err(format!("vkCreateAndroidSurfaceKHR failed ({r:?})"));
            }

            let f_surface_support: FnSurfaceSupport = ctx
                .entry
                .get_instance_proc_addr(
                    ctx.instance.handle(),
                    c"vkGetPhysicalDeviceSurfaceSupportKHR".as_ptr(),
                )
                .map(|p| std::mem::transmute(p))
                .ok_or_else(|| "vkGetPhysicalDeviceSurfaceSupportKHR missing".to_string())?;
            if f_surface_support(ctx.phys, ctx.family, surface) == 0 {
                return Err("surface not supported on this queue family".to_string());
            }

            let f_surface_formats: FnSurfaceFormats = ctx
                .entry
                .get_instance_proc_addr(
                    ctx.instance.handle(),
                    c"vkGetPhysicalDeviceSurfaceFormatsKHR".as_ptr(),
                )
                .map(|p| std::mem::transmute(p))
                .ok_or_else(|| "vkGetPhysicalDeviceSurfaceFormatsKHR missing".to_string())?;
            let mut fmt_count: u32 = 0;
            let _ = f_surface_formats(ctx.phys, surface, &mut fmt_count, std::ptr::null_mut());
            let mut fmt = vk::SurfaceFormatKHR {
                format: vk::Format::B8G8R8A8_UNORM,
                color_space: vk::ColorSpaceKHR::SRGB_NONLINEAR,
            };
            if fmt_count > 0 {
                let mut formats = vec![vk::SurfaceFormatKHR::default(); fmt_count as usize];
                let _ = f_surface_formats(ctx.phys, surface, &mut fmt_count, formats.as_mut_ptr());
                for f in formats.iter().take(fmt_count as usize) {
                    if f.format == vk::Format::B8G8R8A8_UNORM {
                        fmt = *f;
                        break;
                    }
                }
            }

            let f_surface_caps: FnSurfaceCaps = ctx
                .entry
                .get_instance_proc_addr(
                    ctx.instance.handle(),
                    c"vkGetPhysicalDeviceSurfaceCapabilitiesKHR".as_ptr(),
                )
                .map(|p| std::mem::transmute(p))
                .ok_or_else(|| "vkGetPhysicalDeviceSurfaceCapabilitiesKHR missing".to_string())?;
            let mut caps = vk::SurfaceCapabilitiesKHR::default();
            let r = f_surface_caps(ctx.phys, surface, &mut caps);
            if r != vk::Result::SUCCESS {
                return Err(format!(
                    "vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed ({r:?})"
                ));
            }
            let extent = if caps.current_extent.width != 0xFFFF_FFFF {
                caps.current_extent
            } else {
                vk::Extent2D { width: w, height: h }
            };

            let f_create_swapchain: FnCreateSwapchain =
                std::mem::transmute(dev_proc(ctx, c"vkCreateSwapchainKHR")?);
            let f_swapchain_images: FnSwapchainImages =
                std::mem::transmute(dev_proc(ctx, c"vkGetSwapchainImagesKHR")?);
            let f_acquire_image: FnAcquireImage =
                std::mem::transmute(dev_proc(ctx, c"vkAcquireNextImageKHR")?);
            let f_present: FnPresent =
                std::mem::transmute(dev_proc(ctx, c"vkQueuePresentKHR")?);
            let f_destroy_swapchain: FnDestroySwapchain =
                std::mem::transmute(dev_proc(ctx, c"vkDestroySwapchainKHR")?);
            let f_destroy_surface: FnDestroySurface = ctx
                .entry
                .get_instance_proc_addr(
                    ctx.instance.handle(),
                    c"vkDestroySurfaceKHR".as_ptr(),
                )
                .map(|p| std::mem::transmute(p))
                .ok_or_else(|| "vkDestroySurfaceKHR missing".to_string())?;

            let mut min_count = caps.min_image_count + 1;
            if caps.max_image_count > 0 && min_count > caps.max_image_count {
                min_count = caps.max_image_count;
            }
            let mut composite = vk::CompositeAlphaFlagsKHR::OPAQUE;
            if !caps.supported_composite_alpha.contains(vk::CompositeAlphaFlagsKHR::OPAQUE) {
                composite = vk::CompositeAlphaFlagsKHR::INHERIT;
            }
            let mut swci = vk::SwapchainCreateInfoKHR::default();
            swci.s_type = vk::StructureType::SWAPCHAIN_CREATE_INFO_KHR;
            swci.surface = surface;
            swci.min_image_count = min_count;
            swci.image_format = fmt.format;
            swci.image_color_space = fmt.color_space;
            swci.image_extent = extent;
            swci.image_array_layers = 1;
            swci.image_usage =
                vk::ImageUsageFlags::COLOR_ATTACHMENT | vk::ImageUsageFlags::TRANSFER_DST;
            swci.image_sharing_mode = vk::SharingMode::EXCLUSIVE;
            swci.pre_transform = caps.current_transform;
            swci.composite_alpha = composite;
            // FIFO selalu: gerbang M4 tanpa tearing (spec), bukan IMMEDIATE.
            swci.present_mode = vk::PresentModeKHR::FIFO;
            swci.clipped = vk::TRUE;
            let mut swapchain = vk::SwapchainKHR::null();
            let r = f_create_swapchain(ctx.device.handle(), &swci, std::ptr::null(), &mut swapchain);
            if r != vk::Result::SUCCESS {
                return Err(format!("vkCreateSwapchainKHR failed ({r:?})"));
            }

            let mut img_count: u32 = 0;
            let _ = f_swapchain_images(ctx.device.handle(), swapchain, &mut img_count, std::ptr::null_mut());
            let mut images = vec![vk::Image::null(); img_count as usize];
            let r =
                f_swapchain_images(ctx.device.handle(), swapchain, &mut img_count, images.as_mut_ptr());
            if r != vk::Result::SUCCESS {
                return Err(format!("vkGetSwapchainImagesKHR failed ({r:?})"));
            }
            images.truncate(img_count as usize);

            // Dua slot submit (in-flight <= 2).
            let mut img_sems = Vec::new();
            let mut ren_sems = Vec::new();
            let mut fences = Vec::new();
            for _ in 0..2 {
                let mut sc = vk::SemaphoreCreateInfo::default();
                sc.s_type = vk::StructureType::SEMAPHORE_CREATE_INFO;
                img_sems.push(
                    ctx.device
                        .create_semaphore(&sc, None)
                        .map_err(|e| format!("vkCreateSemaphore failed ({e:?})"))?,
                );
                ren_sems.push(
                    ctx.device
                        .create_semaphore(&sc, None)
                        .map_err(|e| format!("vkCreateSemaphore failed ({e:?})"))?,
                );
                let mut fc = vk::FenceCreateInfo::default();
                fc.s_type = vk::StructureType::FENCE_CREATE_INFO;
                fences.push(
                    ctx.device
                        .create_fence(&fc, None)
                        .map_err(|e| format!("vkCreateFence failed ({e:?})"))?,
                );
            }

            // Satu command buffer per slot present (I1: cb bersama lintas-slot
            // = reset submit pending). Pool sama; bebas bersama pool (dibebaskan
            // destroy_command_pool di VkContext::drop).
            let mut cbs = [vk::CommandBuffer::null(); 2];
            for cb in cbs.iter_mut() {
                let mut cai = vk::CommandBufferAllocateInfo::default();
                cai.s_type = vk::StructureType::COMMAND_BUFFER_ALLOCATE_INFO;
                cai.command_pool = ctx.pool;
                cai.level = vk::CommandBufferLevel::PRIMARY;
                cai.command_buffer_count = 1;
                *cb = ctx
                    .device
                    .allocate_command_buffers(&cai)
                    .map_err(|e| format!("vkAllocateCommandBuffers (slot) failed ({e:?})"))?
                    .into_iter()
                    .next()
                    .ok_or_else(|| "no command buffer".to_string())?;
            }

            Ok(Self {
                chain,
                surface,
                swapchain,
                images,
                extent,
                img_sems,
                ren_sems,
                fences,
                cbs,
                slot: 0,
                slot_submitted: [false; 2],
                slot_in_flight: [false; 2],
                present_queue: PresentQueue::new(),
                gen_slot: GenSlot::new(),
                last_real_import: None,
                prev_real_import: None,
                out_idx: 0,
                real_seen: false,
                last_real_seq: 0,
                real_w: 0,
                real_h: 0,
                last_acquire: None,
                period_ns: 0,
                period_samples: Vec::new(),
                gen_wall: Vec::new(),
                f_acquire_image,
                f_present,
                f_destroy_swapchain,
                f_destroy_surface,
            })
        }
    }

    /// Impor frame nyata (TRANSFER_SRC) dan jadikan frame ulang terakhir.
    /// Referensi AHB TIDAK dilepas di sini: ring tetap memilikinya sampai
    /// frame ter-evict/drain (kepemilikan C1) — import memegang memori
    /// selama VkImage hidup.
    ///
    /// Penghancuran impor lama ditunda satu generasi: `last` -> `prev`, dan
    /// `prev` yang lama baru dihancurkan sekarang. Aman karena pengganti
    /// terjadi pada slot yang bergantian: fence slot ini (sudah di-wait di
    /// awal slot) menjamin blit dua present lalu — pembaca `prev` lama —
    /// sudah selesai.
    fn import_real(&mut self, handle: u64) -> Result<(), String> {
        let buf = handle as *mut ffi::AHardwareBuffer;
        let d = ahb::describe(buf);
        let (fmt, alloc, bits, _ext) = ahb::get_props(&self.chain.ctx, buf)?;
        let imp = ahb::import_image(
            &self.chain.ctx,
            buf,
            fmt,
            &d,
            alloc,
            bits,
            vk::ImageUsageFlags::TRANSFER_SRC,
        )?;
        self.real_w = d.width as i32;
        self.real_h = d.height as i32;
        if let Some(old) = self.last_real_import.replace(imp) {
            if let Some(prev) = self.prev_real_import.replace(old) {
                ahb::destroy_imported(&self.chain.ctx, prev);
            }
        }
        Ok(())
    }

    /// Generasi blocking: impor A+B (SAMPLED), generate_pair ke gambar keluaran
    /// bergantian, cleanup impor. Mengembalikan wall µs. Referensi AHB A/B
    /// TIDAK dilepas di sini (kepemilikan ring/C1): import di bawah memegang
    /// memori selama generasi; pelepasan terjadi saat evict/drain.
    fn generate(&mut self, ah: u64, bh: u64, t: f32, out_idx: usize) -> Result<i64, String> {
        let ba = ah as *mut ffi::AHardwareBuffer;
        let bb = bh as *mut ffi::AHardwareBuffer;
        let t0 = Instant::now();
        let da = ahb::describe(ba);
        let db = ahb::describe(bb);
        let (fa, alloc_a, bits_a, _e1) = ahb::get_props(&self.chain.ctx, ba)?;
        let (fb, alloc_b, bits_b, _e2) = ahb::get_props(&self.chain.ctx, bb)?;
        let imp_a = ahb::import_image(
            &self.chain.ctx, ba, fa, &da, alloc_a, bits_a, vk::ImageUsageFlags::SAMPLED,
        )?;
        let imp_b =
            match ahb::import_image(&self.chain.ctx, bb, fb, &db, alloc_b, bits_b, vk::ImageUsageFlags::SAMPLED) {
                Ok(v) => v,
                Err(e) => {
                    ahb::destroy_imported(&self.chain.ctx, imp_a);
                    return Err(e);
                }
            };
        let r = self.chain.generate_pair(&imp_a, &imp_b, t, out_idx);
        ahb::destroy_imported(&self.chain.ctx, imp_a);
        ahb::destroy_imported(&self.chain.ctx, imp_b);
        r?;
        Ok(t0.elapsed().as_micros() as i64)
    }

    /// Blit `src` ke swap image `img_idx` + submit + present pada slot saat ini.
    fn blit_present(&mut self, src: vk::Image, kind: SrcKind, img_idx: u32) -> Result<(), String> {
        unsafe {
            let ctx = &self.chain.ctx;
            let slot = self.slot;
            let cb = self.cbs[slot];
            ctx.device
                .reset_command_buffer(cb, vk::CommandBufferResetFlags::empty())
                .map_err(|e| format!("vkResetCommandBuffer (present) ({e:?})"))?;
            let mut bi = vk::CommandBufferBeginInfo::default();
            bi.s_type = vk::StructureType::COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT;
            ctx.device
                .begin_command_buffer(cb, &bi)
                .map_err(|e| format!("vkBeginCommandBuffer (present) ({e:?})"))?;

            let transfer_stage = vk::PipelineStageFlags::TRANSFER;
            match kind {
                SrcKind::FreshImported => {
                    let b = VkContext::image_barrier(
                        src,
                        vk::ImageLayout::UNDEFINED,
                        vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                        vk::PipelineStageFlags::TOP_OF_PIPE,
                        transfer_stage,
                        vk::AccessFlags::empty(),
                        vk::AccessFlags::TRANSFER_READ,
                    );
                    ctx.device.cmd_pipeline_barrier(
                        cb,
                        vk::PipelineStageFlags::TOP_OF_PIPE,
                        transfer_stage,
                        vk::DependencyFlags::empty(),
                        &[],
                        &[],
                        &[b],
                    );
                }
                SrcKind::Generated => {
                    let b = VkContext::image_barrier(
                        src,
                        vk::ImageLayout::GENERAL,
                        vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                        vk::PipelineStageFlags::COMPUTE_SHADER,
                        transfer_stage,
                        vk::AccessFlags::SHADER_WRITE,
                        vk::AccessFlags::TRANSFER_READ,
                    );
                    ctx.device.cmd_pipeline_barrier(
                        cb,
                        vk::PipelineStageFlags::COMPUTE_SHADER,
                        transfer_stage,
                        vk::DependencyFlags::empty(),
                        &[],
                        &[],
                        &[b],
                    );
                }
                SrcKind::Repeated => {}
            }

            let dst = self.images[img_idx as usize];
            let b = VkContext::image_barrier(
                dst,
                vk::ImageLayout::UNDEFINED,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                transfer_stage,
                vk::AccessFlags::empty(),
                vk::AccessFlags::TRANSFER_WRITE,
            );
            ctx.device.cmd_pipeline_barrier(
                cb,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                transfer_stage,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[b],
            );

            let (src_w, src_h) = match kind {
                SrcKind::Generated => (self.chain.full_w() as i32, self.chain.full_h() as i32),
                _ => (self.real_w, self.real_h),
            };
            let mut blit = vk::ImageBlit::default();
            blit.src_subresource = vk::ImageSubresourceLayers {
                aspect_mask: vk::ImageAspectFlags::COLOR,
                mip_level: 0,
                base_array_layer: 0,
                layer_count: 1,
            };
            blit.src_offsets = [
                vk::Offset3D { x: 0, y: 0, z: 0 },
                vk::Offset3D { x: src_w, y: src_h, z: 1 },
            ];
            blit.dst_subresource = blit.src_subresource;
            blit.dst_offsets = [
                vk::Offset3D { x: 0, y: 0, z: 0 },
                vk::Offset3D {
                    x: self.extent.width as i32,
                    y: self.extent.height as i32,
                    z: 1,
                },
            ];
            ctx.device.cmd_blit_image(
                cb,
                src,
                vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                dst,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                &[blit],
                vk::Filter::LINEAR,
            );

            let b = VkContext::image_barrier(
                dst,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                vk::ImageLayout::PRESENT_SRC_KHR,
                transfer_stage,
                vk::PipelineStageFlags::BOTTOM_OF_PIPE,
                vk::AccessFlags::TRANSFER_WRITE,
                vk::AccessFlags::empty(),
            );
            ctx.device.cmd_pipeline_barrier(
                cb,
                transfer_stage,
                vk::PipelineStageFlags::BOTTOM_OF_PIPE,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[b],
            );
            if let SrcKind::Generated = kind {
                // Kembalikan keluaran chain ke GENERAL untuk generasi berikutnya.
                let b = VkContext::image_barrier(
                    src,
                    vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                    vk::ImageLayout::GENERAL,
                    transfer_stage,
                    vk::PipelineStageFlags::COMPUTE_SHADER,
                    vk::AccessFlags::TRANSFER_READ,
                    vk::AccessFlags::SHADER_WRITE,
                );
                ctx.device.cmd_pipeline_barrier(
                    cb,
                    transfer_stage,
                    vk::PipelineStageFlags::COMPUTE_SHADER,
                    vk::DependencyFlags::empty(),
                    &[],
                    &[],
                    &[b],
                );
            }

            ctx.device
                .end_command_buffer(cb)
                .map_err(|e| format!("vkEndCommandBuffer (present) ({e:?})"))?;

            let mut si = vk::SubmitInfo::default();
            si.s_type = vk::StructureType::SUBMIT_INFO;
            si.wait_semaphore_count = 1;
            si.p_wait_semaphores = &self.img_sems[slot];
            let stage = vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT;
            si.p_wait_dst_stage_mask = &stage;
            si.command_buffer_count = 1;
            si.p_command_buffers = &cb;
            si.signal_semaphore_count = 1;
            si.p_signal_semaphores = &self.ren_sems[slot];
            ctx.device
                .queue_submit(ctx.queue, &[si], self.fences[slot])
                .map_err(|e| format!("vkQueueSubmit (present) failed ({e:?})"))?;
            self.slot_submitted[slot] = true;
            self.slot_in_flight[slot] = true;

            let mut pi = vk::PresentInfoKHR::default();
            pi.s_type = vk::StructureType::PRESENT_INFO_KHR;
            pi.wait_semaphore_count = 1;
            pi.p_wait_semaphores = &self.ren_sems[slot];
            pi.swapchain_count = 1;
            pi.p_swapchains = &self.swapchain;
            pi.p_image_indices = &img_idx;
            let pr = (self.f_present)(ctx.device.handle(), &pi);
            if pr != vk::Result::SUCCESS {
                return Err(format!("vkQueuePresentKHR failed ({pr:?})"));
            }

            self.present_queue.submit();
            Ok(())
        }
    }
}

impl Drop for EngineVk {
    fn drop(&mut self) {
        unsafe {
            let ctx = &self.chain.ctx;
            let _ = ctx.device.device_wait_idle();
            for f in &self.fences {
                let _ = ctx.device.destroy_fence(*f, None);
            }
            for s in &self.img_sems {
                let _ = ctx.device.destroy_semaphore(*s, None);
            }
            for s in &self.ren_sems {
                let _ = ctx.device.destroy_semaphore(*s, None);
            }
            (self.f_destroy_swapchain)(ctx.device.handle(), self.swapchain, std::ptr::null());
            (self.f_destroy_surface)(ctx.instance.handle(), self.surface, std::ptr::null());
            if let Some(imp) = self.last_real_import.take() {
                ahb::destroy_imported(ctx, imp);
            }
            if let Some(imp) = self.prev_real_import.take() {
                ahb::destroy_imported(ctx, imp);
            }
        }
    }
}

// ---------------------------------------------------------------- loop mesin

enum SlotOutcome {
    Ok,
    Done(String),
    Failed(String),
}

/// Petakan stamp capture Java (domain System.nanoTime) ke domain Rust lewat
/// jangkar (anchor_j0, anchor_r0) — kedua clock CLOCK_MONOTONIC berrate sama.
fn map_stamp(anchor_r0: Instant, anchor_j0: i64, stamp: i64) -> Instant {
    let delta = (stamp - anchor_j0).max(0) as u64;
    anchor_r0 + Duration::from_nanos(delta)
}

/// Lepas referensi AHB frame retired (kepemilikan engine — lihat ring.rs).
/// Dipanggil thread mesin hanya setelah generasi terkait selesai: impor
/// mereka sudah hancur, dan frame retired tidak lagi terjangkau import
/// mendatang (bukan bagian a/b ring).
///
/// Referensi retired boleh dilepas sedangkan impor NYATANYA
/// (`last_real_import`) masih hidup: VkImage hasil impor AHB memegang
/// referensi AHB sendiri selama hidupnya (asumsi umur yang sama dengan
/// vkbench.cpp:3427) — memori tetap hidup untuk blit yang masih pending.
fn release_retired(state: &Arc<Mutex<EngineState>>) {
    let retired = state.lock().unwrap().ring.take_retired();
    for f in retired {
        unsafe { ffi::AHardwareBuffer_release(f.handle as *mut ffi::AHardwareBuffer) };
    }
}

/// Pembungkus thread mesin: panic apa pun (lock poison, bug) tidak boleh
/// meninggalkan fase `Running` selamanya — state selalu berujung (I4).
fn engine_loop(
    vk: EngineVk,
    state: Arc<Mutex<EngineState>>,
    stop: Arc<AtomicBool>,
    duration: Duration,
    start: Instant,
    j0_ns: i64,
) {
    let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        engine_loop_inner(vk, state.clone(), stop, duration, start, j0_ns)
    }));
    if res.is_err() {
        let mut st = match state.lock() {
            Ok(g) => g,
            Err(p) => p.into_inner(),
        };
        st.phase = Phase::Failed;
        st.reason = "engine thread panicked".to_string();
    }
}

fn engine_loop_inner(
    vk: EngineVk,
    state: Arc<Mutex<EngineState>>,
    stop: Arc<AtomicBool>,
    duration: Duration,
    start: Instant,
    j0_ns: i64,
) {
    let mut vk = vk;
    // Warmup: tunggu frame pertama (present sebelum ada frame = gambar kosong).
    while !stop.load(Ordering::SeqCst) && start.elapsed() < duration {
        if state.lock().unwrap().ring.latest().is_some() {
            break;
        }
        std::thread::sleep(Duration::from_millis(5));
    }
    if stop.load(Ordering::SeqCst) {
        finish(&mut vk, &state, "stopped before first frame", Phase::Done, start, duration);
        return;
    }
    if start.elapsed() >= duration {
        finish(&mut vk, &state, "duration reached before first frame", Phase::Done, start, duration);
        return;
    }
    while !stop.load(Ordering::SeqCst) && start.elapsed() < duration {
        match engine_slot(&mut vk, &state, start, j0_ns) {
            SlotOutcome::Ok => {}
            SlotOutcome::Done(reason) => {
                finish(&mut vk, &state, &reason, Phase::Done, start, duration);
                return;
            }
            SlotOutcome::Failed(reason) => {
                finish(&mut vk, &state, &reason, Phase::Failed, start, duration);
                return;
            }
        }
    }
    finish(&mut vk, &state, "duration reached", Phase::Done, start, duration);
}

/// Satu slot vsync: reap fence slot -> acquire -> generasi? -> nyata? -> ulang?
fn engine_slot(
    vk: &mut EngineVk,
    state: &Arc<Mutex<EngineState>>,
    start: Instant,
    j0_ns: i64,
) -> SlotOutcome {
    // Rotasi slot; tunggu fence submit sebelumnya (panen kedalaman).
    // Slot yang belum pernah di-submit melewati wait (fence baru = unsignaled;
    // menunggu akan stall). Wait sukses -> reset fence (C2: submit pada fence
    // signaled itu invalid). Wait timeout = berhenti bersih (I3): submit pada
    // fence yang masih pending adalah UB, bukan jalur lanjut.
    vk.slot = (vk.slot + 1) % 2;
    let slot = vk.slot;
    if vk.slot_submitted[slot] {
        let wr = unsafe {
            vk.chain
                .ctx
                .device
                .wait_for_fences(&[vk.fences[slot]], true, 200_000_000)
        };
        match wr {
            Ok(()) => {
                vk.present_queue.reap();
                if let Err(e) = unsafe { vk.chain.ctx.device.reset_fences(&[vk.fences[slot]]) } {
                    return SlotOutcome::Failed(format!("reset fence ({e:?})"));
                }
                vk.slot_in_flight[slot] = false;
            }
            Err(e) => return SlotOutcome::Failed(format!("fence wait timeout ({e:?})")),
        }
    }

    // Acquire: FIFO mempace loop ke vsync.
    let t_acq = Instant::now();
    let mut img_idx: u32 = 0;
    let ar = unsafe {
        (vk.f_acquire_image)(
            vk.chain.ctx.device.handle(),
            vk.swapchain,
            u64::MAX,
            vk.img_sems[slot],
            vk::Fence::null(),
            &mut img_idx,
        )
    };
    if ar != vk::Result::SUCCESS {
        return SlotOutcome::Done(format!("surface lost or acquire failed ({ar:?})"));
    }

    // Pengukuran pacing + missed vsync (gap acquire > 1.5x periode).
    if let Some(last) = vk.last_acquire {
        let gap = t_acq.duration_since(last).as_nanos() as i64;
        if vk.period_samples.len() < 30 {
            vk.period_samples.push(gap);
        }
        if vk.period_ns == 0 && vk.period_samples.len() >= 8 {
            let mut s = vk.period_samples.clone();
            s.sort_unstable();
            vk.period_ns = s[s.len() / 2];
            state.lock().unwrap().period_ns = vk.period_ns;
        }
        if vk.period_ns > 0 && missed_vsync(gap, vk.period_ns) {
            state.lock().unwrap().missed += 1;
        }
    }
    vk.last_acquire = Some(t_acq);

    // Elapsed live untuk laporan running.
    {
        let mut st = state.lock().unwrap();
        st.elapsed_s = start.elapsed().as_secs_f64();
    }

    // 1. Peluang generasi: pasangan tersedia + slot bebas.
    let gen_job: Option<(u64, u64, f32, u64, i64)> = {
        let mut st = state.lock().unwrap();
        if let Some(f) = st.ring.latest() {
            if vk.gen_slot.can_take(f.seq) {
                if let Some((a, b)) = st.ring.take_pair() {
                    let t = st.ring.t_calc();
                    let bseq = b.seq;
                    let bstamp = b.stamp_ns;
                    vk.gen_slot.start(bseq);
                    Some((a.handle, b.handle, t, bseq, bstamp))
                } else {
                    None
                }
            } else {
                None
            }
        } else {
            None
        }
    };
    if let Some((ah, bh, t, bseq, bstamp)) = gen_job {
        // Gilir gambar keluaran (double buffer): generasi N dan N+1 menulis
        // gambar berbeda, blit pending tidak pernah dibaca saat ditimpa.
        let out_idx = vk.out_idx;
        vk.out_idx ^= 1;
        match vk.generate(ah, bh, t, out_idx) {
            Ok(wall_us) => {
                vk.gen_wall.push(wall_us);
                vk.gen_slot.finish();
                // Lepas referensi frame retired (evict saat generasi; impor
                // mereka sudah hancur — aman dilepas sekarang).
                release_retired(state);
                let relevant = state.lock().unwrap().ring.finish_generated(bseq);
                if relevant {
                    let out = vk.chain.out_image(out_idx);
                    if let Err(e) = vk.blit_present(out, SrcKind::Generated, img_idx) {
                        return SlotOutcome::Failed(format!("present generated: {e}"));
                    }
                    let mut st = state.lock().unwrap();
                    st.presented_gen += 1;
                    st.t_samples.push(t);
                    let lat = Instant::now().duration_since(map_stamp(start, j0_ns, bstamp));
                    st.latency_gen_us.push(lat.as_micros().max(0) as i64);
                    return SlotOutcome::Ok;
                }
                state.lock().unwrap().skipped_gen += 1;
            }
            Err(e) => {
                vk.gen_slot.finish();
                return SlotOutcome::Failed(format!("generate: {e}"));
            }
        }
    }

    // 2. Frame nyata baru: segera, tanpa menunggu generasi. Frame pertama
    // selalu diterima — seq capture bisa mulai dari 0 dan `last_real_seq`
    // awal juga 0, sehingga perbandingan seq murni akan menolak frame
    // pertama (dead-end "no frame to present", review round 2).
    let new_real: Option<(u64, u64, i64)> = {
        let st = state.lock().unwrap();
        let latest = st.ring.latest();
        let fresh = match (vk.real_seen, latest) {
            (_, Some(f)) if !vk.real_seen => Some(f),
            (true, Some(f)) if f.seq > vk.last_real_seq => Some(f),
            _ => None,
        };
        fresh.map(|f| (f.handle, f.seq, f.stamp_ns))
    };
    if let Some((h, seq, stamp)) = new_real {
        if let Err(e) = vk.import_real(h) {
            return SlotOutcome::Failed(format!("import real: {e}"));
        }
        vk.last_real_seq = seq;
        vk.real_seen = true;
        if let Some(img) = vk.last_real_import.map(|i| i.image) {
            if let Err(e) = vk.blit_present(img, SrcKind::FreshImported, img_idx) {
                return SlotOutcome::Failed(format!("present real: {e}"));
            }
            let mut st = state.lock().unwrap();
            st.presented_real += 1;
            let lat = Instant::now().duration_since(map_stamp(start, j0_ns, stamp));
            st.latency_real_us.push(lat.as_micros().max(0) as i64);
            return SlotOutcome::Ok;
        }
    }

    // 3. Tidak ada yang baru: present ulang frame nyata terakhir.
    if let Some(imp) = vk.last_real_import {
        if let Err(e) = vk.blit_present(imp.image, SrcKind::Repeated, img_idx) {
            return SlotOutcome::Failed(format!("present repeat: {e}"));
        }
        state.lock().unwrap().presented_repeat += 1;
        return SlotOutcome::Ok;
    }
    SlotOutcome::Failed("no frame to present".into())
}

/// Urutan stop: beri antrean kesempatan selesai (wait fence in-flight, batas
/// 2 dtk — submit normal selesai < 1 vsync; yang lewat batas = tersangkut
/// sungguhan) -> hitung outstanding (gerbang M4: tidak ada frame tertinggal;
/// tidak tautologi karena fence macet/lost terdeteksi di sini, bukan selalu 0
/// seperti menghitung setelah `wait_idle`) -> idle -> uras ring (lepas semua
/// referensi AHB) -> mirror statistik ke state.
fn finish(
    vk: &mut EngineVk,
    state: &Arc<Mutex<EngineState>>,
    reason: &str,
    phase: Phase,
    start: Instant,
    duration: Duration,
) {
    let outstanding = unsafe {
        for s in 0..2 {
            if vk.slot_in_flight[s] {
                let _ = vk
                    .chain
                    .ctx
                    .device
                    .wait_for_fences(&[vk.fences[s]], true, 2_000_000_000);
            }
        }
        (0..2)
            .filter(|s| {
                vk.slot_in_flight[*s]
                    && vk.chain
                        .ctx
                        .device
                        .wait_for_fences(&[vk.fences[*s]], true, 0)
                        .is_err()
            })
            .count() as i64
    };
    unsafe {
        let _ = vk.chain.ctx.device.device_wait_idle();
    }
    // Fase + statistik + uras ring dalam SATU critical section: push_frame
    // yang menyusul selalu melihat fase final dan melepas referensinya
    // sendiri (menutup jendela bocor drain-vs-flip, review round 2). Lock
    // toleran poison — konsisten dengan tempat lain; uras tetap terjadi.
    // Uras aman setelah wait_idle: tidak ada impor yang membaca memori frame.
    let leftover = {
        let mut st = match state.lock() {
            Ok(g) => g,
            Err(p) => p.into_inner(),
        };
        st.depth_at_stop = outstanding;
        st.depth_max = vk.present_queue.depth_max();
        st.period_ns = vk.period_ns;
        st.gen_wall_us = std::mem::take(&mut vk.gen_wall);
        st.elapsed_s = start.elapsed().as_secs_f64();
        st.duration_s = duration.as_secs_f64();
        st.phase = phase;
        st.reason = reason.to_string();
        st.ring.drain()
    };
    for f in leftover {
        unsafe { ffi::AHardwareBuffer_release(f.handle as *mut ffi::AHardwareBuffer) };
    }
}