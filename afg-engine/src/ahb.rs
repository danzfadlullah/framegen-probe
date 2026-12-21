//! Impor AHardwareBuffer ke Vulkan + pengukuran self-test mode 0.
//! Port dari vkbench.cpp: `ahbPoint` (1209), `ahbCpuPoints` (1219),
//! `ahbSample` (1276), `ahbImport` (1345). Layout `vals`/`rgb` identik dengan
//! `nativeAhbImport` supaya perakitan laporan Java (runAhbTest) bisa dipakai ulang.

use ash::vk;
use std::ffi::c_void;
use std::time::Instant;

use crate::ffi::{self, AHardwareBuffer, AHardwareBufferDesc, ARect};
use crate::vk::{memory_type, Push, VkContext};

/// Describe buffer capture.
pub fn describe(buf: *mut AHardwareBuffer) -> AHardwareBufferDesc {
    unsafe {
        let mut d = AHardwareBufferDesc::default();
        ffi::AHardwareBuffer_describe(buf, &mut d);
        d
    }
}

/// vkGetAndroidHardwareBufferPropertiesANDROID.
/// Mengembalikan (VkFormat, allocationSize, memoryTypeBits, externalFormat).
pub fn get_props(
    ctx: &VkContext,
    buf: *mut AHardwareBuffer,
) -> Result<(vk::Format, u64, u32, u64), String> {
    unsafe {
        let mut fp = vk::AndroidHardwareBufferFormatPropertiesANDROID::default();
        fp.s_type = vk::StructureType::ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
        let mut p = vk::AndroidHardwareBufferPropertiesANDROID::default();
        p.s_type = vk::StructureType::ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
        p.p_next = std::ptr::from_mut(&mut fp).cast::<c_void>();
        let r = (ctx.get_ahb_props)(
            ctx.device.handle(),
            buf.cast::<c_void>(),
            std::ptr::from_mut(&mut p).cast::<c_void>(),
        );
        if r != 0 {
            return Err(format!(
                "vkGetAndroidHardwareBufferPropertiesANDROID failed (VkResult {r})"
            ));
        }
        Ok((fp.format, p.allocation_size, p.memory_type_bits, fp.external_format))
    }
}

/// Gambar impor AHB: VkImage + dedicated memory + view (tanpa salin).
/// Port dari bagian impor `ahbImport` (vkbench.cpp:1376-1438).
/// Handle ash bersifat Copy — derive aman (duplikat handle = rujukan yang sama;
/// destroy hanya boleh dipanggil sekali per handle oleh pemanggil).
#[derive(Clone, Copy)]
pub struct ImportedAhb {
    pub image: vk::Image,
    pub mem: vk::DeviceMemory,
    pub view: vk::ImageView,
}

#[allow(clippy::too_many_arguments)]
pub fn import_image(
    ctx: &VkContext,
    buf: *mut AHardwareBuffer,
    fmt: vk::Format,
    desc: &AHardwareBufferDesc,
    alloc_size: u64,
    mem_type_bits: u32,
    usage: vk::ImageUsageFlags,
) -> Result<ImportedAhb, String> {
    unsafe {
        let mp = ctx.instance.get_physical_device_memory_properties(ctx.phys);

        let mut ext = vk::ExternalMemoryImageCreateInfo::default();
        ext.s_type = vk::StructureType::EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        ext.handle_types = crate::vk::ahb_handle_bit();

        let mut ci = vk::ImageCreateInfo::default();
        ci.s_type = vk::StructureType::IMAGE_CREATE_INFO;
        ci.p_next = std::ptr::from_mut(&mut ext).cast::<c_void>();
        ci.image_type = vk::ImageType::TYPE_2D;
        ci.format = fmt;
        ci.extent = vk::Extent3D {
            width: desc.width,
            height: desc.height,
            depth: 1,
        };
        ci.mip_levels = 1;
        ci.array_layers = if desc.layers > 0 { desc.layers } else { 1 };
        ci.samples = vk::SampleCountFlags::TYPE_1;
        ci.tiling = vk::ImageTiling::OPTIMAL;
        ci.usage = usage;
        ci.sharing_mode = vk::SharingMode::EXCLUSIVE;
        ci.initial_layout = vk::ImageLayout::UNDEFINED;

        let image = ctx
            .device
            .create_image(&ci, None)
            .map_err(|e| format!("vkCreateImage (capture buffer) failed ({e:?})"))?;

        let req = ctx.device.get_image_memory_requirements(image);

        let mut import = vk::ImportAndroidHardwareBufferInfoANDROID::default();
        import.s_type = vk::StructureType::IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
        import.buffer = buf.cast::<c_void>();

        let mut ded = vk::MemoryDedicatedAllocateInfo::default();
        ded.s_type = vk::StructureType::MEMORY_DEDICATED_ALLOCATE_INFO;
        ded.image = image;
        ded.p_next = std::ptr::from_mut(&mut import).cast::<c_void>();

        let mut ai = vk::MemoryAllocateInfo::default();
        ai.s_type = vk::StructureType::MEMORY_ALLOCATE_INFO;
        ai.allocation_size = alloc_size;
        ai.memory_type_index = memory_type(
            &mp,
            req.memory_type_bits & mem_type_bits,
            vk::MemoryPropertyFlags::DEVICE_LOCAL,
        );
        ai.p_next = std::ptr::from_mut(&mut ded).cast::<c_void>();

        let mem = ctx.device.allocate_memory(&ai, None).map_err(|e| {
            ctx.device.destroy_image(image, None);
            format!("vkAllocateMemory (capture buffer) failed ({e:?})")
        })?;
        if let Err(e) = ctx.device.bind_image_memory(image, mem, 0) {
            ctx.device.free_memory(mem, None);
            ctx.device.destroy_image(image, None);
            return Err(format!("vkBindImageMemory (capture buffer) failed ({e:?})"));
        }

        let mut vci = vk::ImageViewCreateInfo::default();
        vci.s_type = vk::StructureType::IMAGE_VIEW_CREATE_INFO;
        vci.image = image;
        vci.view_type = vk::ImageViewType::TYPE_2D;
        vci.format = fmt;
        vci.subresource_range = vk::ImageSubresourceRange {
            aspect_mask: vk::ImageAspectFlags::COLOR,
            base_mip_level: 0,
            level_count: 1,
            base_array_layer: 0,
            layer_count: 1,
        };
        let view = ctx.device.create_image_view(&vci, None).map_err(|e| {
            ctx.device.free_memory(mem, None);
            ctx.device.destroy_image(image, None);
            format!("vkCreateImageView (capture buffer) failed ({e:?})")
        })?;

        Ok(ImportedAhb { image, mem, view })
    }
}

pub fn destroy_imported(ctx: &VkContext, imp: ImportedAhb) {
    unsafe {
        ctx.device.destroy_image_view(imp.view, None);
        ctx.device.free_memory(imp.mem, None);
        ctx.device.destroy_image(imp.image, None);
    }
}

/// Titik sampel: pusat empat kuadran (port ahbPoint, vkbench.cpp:1209).
fn point(i: usize, d: &AHardwareBufferDesc) -> (i32, i32) {
    let x = (d.width as f32 * ((i & 1) as f32 * 0.5 + 0.25)) as i32;
    let y = (d.height as f32 * ((i >> 1) as f32 * 0.5 + 0.25)) as i32;
    (x, y)
}

/// Sampling 4 titik lewat shader + readback; mengisi px[16] dan waktu µs.
/// Port ahbSample (vkbench.cpp:1276). `first`: transisi gambar impor keluar
/// dari UNDEFINED (niat komentar C++; versi C++ me-barrier `a.out` — bug laten
/// yang ditoleransi driver; port ini me-barrier gambar impor yang benar).
pub fn sample4(
    ctx: &mut VkContext,
    imp: &ImportedAhb,
    w: u32,
    h: u32,
    first: bool,
) -> Result<([f32; 16], i32), String> {
    unsafe {
        let src = vk::DescriptorImageInfo {
            sampler: ctx.sampler,
            image_view: imp.view,
            image_layout: vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
        };
        let mut wd = vk::WriteDescriptorSet::default();
        wd.s_type = vk::StructureType::WRITE_DESCRIPTOR_SET;
        wd.dst_set = ctx.set;
        wd.dst_binding = 0;
        wd.descriptor_count = 1;
        wd.descriptor_type = vk::DescriptorType::COMBINED_IMAGE_SAMPLER;
        wd.p_image_info = &src;
        ctx.device.update_descriptor_sets(&[wd], &[]);

        let t0 = Instant::now();
        ctx.device
            .reset_command_buffer(ctx.cb, vk::CommandBufferResetFlags::empty())
            .map_err(|e| format!("vkResetCommandBuffer (sample) failed ({e:?})"))?;
        let mut bi = vk::CommandBufferBeginInfo::default();
        bi.s_type = vk::StructureType::COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT;
        ctx.device
            .begin_command_buffer(ctx.cb, &bi)
            .map_err(|e| format!("vkBeginCommandBuffer (sample) failed ({e:?})"))?;

        if first {
            let b = VkContext::image_barrier(
                imp.image,
                vk::ImageLayout::UNDEFINED,
                vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::AccessFlags::empty(),
                vk::AccessFlags::SHADER_READ,
            );
            ctx.device.cmd_pipeline_barrier(
                ctx.cb,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[b],
            );
        }

        ctx.device.cmd_bind_pipeline(
            ctx.cb,
            vk::PipelineBindPoint::COMPUTE,
            ctx.pipe,
        );
        ctx.device.cmd_bind_descriptor_sets(
            ctx.cb,
            vk::PipelineBindPoint::COMPUTE,
            ctx.pipe_layout,
            0,
            &[ctx.set],
            &[],
        );
        let push = Push {
            full_w: w as f32,
            full_h: h as f32,
            t: 0.5,
            ..Default::default()
        };
        let bytes: &[u8] =
            std::slice::from_raw_parts((&push as *const Push) as *const u8, 32);
        ctx.device.cmd_push_constants(
            ctx.cb,
            ctx.pipe_layout,
            vk::ShaderStageFlags::COMPUTE,
            0,
            bytes,
        );
        ctx.device.cmd_dispatch(ctx.cb, 1, 1, 1);

        let mut mb = vk::MemoryBarrier::default();
        mb.s_type = vk::StructureType::MEMORY_BARRIER;
        mb.src_access_mask = vk::AccessFlags::SHADER_WRITE;
        mb.dst_access_mask = vk::AccessFlags::TRANSFER_READ;
        ctx.device.cmd_pipeline_barrier(
            ctx.cb,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::PipelineStageFlags::TRANSFER,
            vk::DependencyFlags::empty(),
            &[mb],
            &[],
            &[],
        );
        let region = vk::BufferImageCopy {
            buffer_offset: 0,
            buffer_row_length: 0,
            buffer_image_height: 1,
            image_subresource: vk::ImageSubresourceLayers {
                aspect_mask: vk::ImageAspectFlags::COLOR,
                mip_level: 0,
                base_array_layer: 0,
                layer_count: 1,
            },
            image_offset: vk::Offset3D { x: 0, y: 0, z: 0 },
            image_extent: vk::Extent3D { width: 4, height: 1, depth: 1 },
        };
        ctx.device.cmd_copy_image_to_buffer(
            ctx.cb,
            ctx.out,
            vk::ImageLayout::GENERAL,
            ctx.rb,
            &[region],
        );
        ctx.submit_wait()?;
        let us = t0.elapsed().as_micros() as i32;

        let hptr = ctx.rb_ptr as *const u16;
        let mut px = [0f32; 16];
        for i in 0..16 {
            px[i] = ffi::half_to_float(*hptr.add(i));
        }
        Ok((px, us))
    }
}

/// Baca titik yang sama di CPU (port ahbCpuPoints, vkbench.cpp:1219).
/// Mengisi rgb[0..16] (baca stride seluruh buffer) dan rgb[16..32] (lock rect
/// 1x1). Mengembalikan (rgb, stride, rect_result): rect_result 1 = rect
/// dihormati (pointer berbeda), 2 = diabaikan (pointer sama), 0 = gagal.
pub fn cpu_points(
    buf: *mut AHardwareBuffer,
    d: &AHardwareBufferDesc,
) -> ([f32; 32], i32, i32) {
    unsafe {
        let mut rgb = [-1.0f32; 32];
        let stride = if d.stride > 0 { d.stride as i32 } else { d.width as i32 };
        let mut rect_result = 0i32;

        // Lock seluruh buffer, baca dengan stride.
        let mut base: *mut c_void = std::ptr::null_mut();
        let rc = ffi::AHardwareBuffer_lock(
            buf,
            ffi::AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
            -1,
            std::ptr::null(),
            &mut base,
        );
        if rc == 0 && !base.is_null() {
            for i in 0..4usize {
                let (x, y) = point(i, d);
                let off = (y as i64 * stride as i64 + x as i64) as usize;
                if d.format == ffi::AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM {
                    let b = base as *const u8;
                    for c in 0..3 {
                        rgb[i * 4 + c] = *b.add(off * 4 + c) as f32 / 255.0;
                    }
                } else if d.format == ffi::AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT {
                    let h = base as *const u16;
                    for c in 0..3 {
                        rgb[i * 4 + c] = ffi::half_to_float(*h.add(off * 4 + c));
                    }
                }
            }
            ffi::AHardwareBuffer_unlock(buf, std::ptr::null_mut());
        }

        // Lock rect 1x1 per titik, baca ptr[0].
        let mut first_ptr: *mut c_void = std::ptr::null_mut();
        let mut any = false;
        for i in 0..4usize {
            let (x, y) = point(i, d);
            let rect = ARect {
                left: x,
                top: y,
                right: x + 1,
                bottom: y + 1,
            };
            let mut ptr: *mut c_void = std::ptr::null_mut();
            let rc = ffi::AHardwareBuffer_lock(
                buf,
                ffi::AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
                -1,
                &rect,
                &mut ptr,
            );
            if rc != 0 || ptr.is_null() {
                ffi::AHardwareBuffer_unlock(buf, std::ptr::null_mut());
                continue;
            }
            if i == 0 {
                first_ptr = ptr;
            }
            if any && i == 3 {
                rect_result = if ptr == first_ptr { 2 } else { 1 };
            }
            any = true;
            if d.format == ffi::AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM {
                let b = ptr as *const u8;
                for c in 0..3 {
                    rgb[16 + i * 4 + c] = *b.add(c) as f32 / 255.0;
                }
            } else if d.format == ffi::AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT {
                let h = ptr as *const u16;
                for c in 0..3 {
                    rgb[16 + i * 4 + c] = ffi::half_to_float(*h.add(c));
                }
            }
            ffi::AHardwareBuffer_unlock(buf, std::ptr::null_mut());
        }
        (rgb, stride, rect_result)
    }
}

/// Satu buffer impor + sampling + baca CPU — port penuh `ahbImport`
/// (vkbench.cpp:1345). Layout vals/rgb identik dengan nativeAhbImport:
///   vals[0] impor µs, [1] sample1 µs, [2] lock µs, [3] sample2 µs,
///   [4] ok1, [5] ok2, [6] cadangan, [7] format AHB, [8] hasil lock CPU,
///   [9..10] w/h, [11] layers, [12] VkFormat, [13] stride, [14] hasil rect.
///   rgb[0..15] GPU sebelum lock, [16..31] GPU sesudah, [32..47] CPU stride,
///   [48..63] CPU rect.
/// Return 0 = ok; -1 ekstensi/props gagal; -2 format eksternal; -3 sampling gagal.
pub fn import_sample(
    ctx: &mut VkContext,
    buf: *mut AHardwareBuffer,
    vals: &mut [i32; 16],
    rgb: &mut [f32; 64],
) -> i32 {
    let d = describe(buf);
    vals[7] = d.format as i32;
    vals[9] = d.width as i32;
    vals[10] = d.height as i32;
    vals[11] = d.layers as i32;
    if !ctx.ahb_ext {
        crate::selftest::set_last_error(
            "device extension VK_ANDROID_external_memory_android_hardware_buffer is missing",
        );
        return -1;
    }

    let (fmt, alloc_size, mem_bits, external) = match get_props(ctx, buf) {
        Ok(v) => v,
        Err(e) => {
            crate::selftest::set_last_error(&e);
            return -1;
        }
    };
    vals[12] = fmt.as_raw();
    if fmt == vk::Format::UNDEFINED {
        crate::selftest::set_last_error(&format!(
            "the buffer has an external format ({external}); it needs a VkExternalFormatANDROID and a YCbCr conversion"
        ));
        return -2;
    }

    let t0 = Instant::now();
    let imp = match import_image(
        ctx,
        buf,
        fmt,
        &d,
        alloc_size,
        mem_bits,
        vk::ImageUsageFlags::SAMPLED,
    ) {
        Ok(v) => v,
        Err(e) => {
            crate::selftest::set_last_error(&e);
            return -1;
        }
    };
    vals[0] = t0.elapsed().as_micros() as i32;

    // Sampling 1: buffer seperti datang, sebelum lock CPU apa pun.
    let (px1, us1) = match sample4(ctx, &imp, d.width, d.height, true) {
        Ok(v) => v,
        Err(e) => {
            crate::selftest::set_last_error(&e);
            destroy_imported(ctx, imp);
            return -3;
        }
    };
    rgb[0..16].copy_from_slice(&px1);
    vals[1] = us1;
    vals[4] = 1;

    // Lock CPU menunggu produsen buffer; ukur tunggunya.
    let l0 = Instant::now();
    let mut sync_ptr: *mut c_void = std::ptr::null_mut();
    let lock_rc = unsafe {
        ffi::AHardwareBuffer_lock(
            buf,
            ffi::AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
            -1,
            std::ptr::null(),
            &mut sync_ptr,
        )
    };
    if lock_rc == 0 {
        unsafe { ffi::AHardwareBuffer_unlock(buf, std::ptr::null_mut()) };
    }
    vals[2] = l0.elapsed().as_micros() as i32;
    vals[8] = lock_rc;

    // Sampling 2: buffer yang sama sesudah menunggu.
    let (px2, us2) = match sample4(ctx, &imp, d.width, d.height, false) {
        Ok(v) => v,
        Err(e) => {
            crate::selftest::set_last_error(&e);
            destroy_imported(ctx, imp);
            return -3;
        }
    };
    rgb[16..32].copy_from_slice(&px2);
    vals[3] = us2;
    vals[5] = 1;

    let (cpu, stride, rect_result) = cpu_points(buf, &d);
    rgb[32..64].copy_from_slice(&cpu);
    vals[13] = stride;
    vals[14] = rect_result;
    vals[6] = 1;

    destroy_imported(ctx, imp);
    0
}