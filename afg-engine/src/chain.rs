//! Rantai LSFG (search gerak + warp) one level r1 dan baseline cross-fade —
//! port `Qual` (vkbench.cpp:1580-2251), dibatasi satu chain + fade. Dipakai
//! self-test mode 1; engine Task 6 memakai ulang rantai ini.
//!
//! Plan one level r1 = `kPlans[3]` (vkbench.cpp:1576): search di ukuran 1/4
//! radius 1 (pola 3x3 blok = 81 tap), lalu warp penuh. Cross-fade = warp
//! dengan medan offset nol (plan fade).

use ash::vk;
use std::ffi::c_void;
use std::time::Instant;

use crate::ahb::{self, ImportedAhb};
use crate::ffi::AHardwareBuffer;
use crate::selftest;
use crate::vk::{memory_type, Push, VkContext};

static WARP_SPV: &[u8] = include_bytes!("../../app/src/main/cpp/shaders/lsfg_warp.spv");
static TILED_SPV: &[u8] = include_bytes!("../../app/src/main/cpp/shaders/lsfg_tiled.spv");
static DIFF_SPV: &[u8] = include_bytes!("../../app/src/main/cpp/shaders/lsfg_diff.spv");

// Disiplin: satu thread memakai chain pada satu waktu; Task 6 memindahkan
// Chain ke thread engine (vk handle ash bukan Send otomatis).
unsafe impl Send for Chain {}

/// Persentil nearest-rank dari vektor waktu µs (port pct vkbench Java-side).
fn percentile(v: &[i32], q: f64) -> i32 {
    if v.is_empty() {
        return 0;
    }
    let mut s = v.to_vec();
    s.sort_unstable();
    let idx = (q * (s.len() as f64 - 1.0)).round() as usize;
    s[idx.min(s.len() - 1)]
}

pub struct Chain {
    pub ctx: VkContext,
    sampler: vk::Sampler,
    layout: vk::DescriptorSetLayout,
    pools: [vk::DescriptorPool; 4],
    /// 0 search, 1 warp, 2 coarse, 3 diff — satu pool per set (preseden v38).
    sets: [vk::DescriptorSet; 4],
    pipe_layout: vk::PipelineLayout,
    warp: vk::Pipeline,
    tiled: vk::Pipeline,
    diff: vk::Pipeline,
    full_w: u32,
    full_h: u32,
    grid_w: u32,
    grid_h: u32,
    out: vk::Image,
    out_mem: vk::DeviceMemory,
    out_view: vk::ImageView,
    /// View kedua dari gambar yang sama, agar pass diff bisa me-sample hasilnya.
    out_sampled: vk::ImageView,
    /// Keluaran kedua (double buffer sesuai spec): generasi N dan N+1 menulis
    /// gambar bergantian, sehingga blit present yang masih di antrean (<= 2
    /// slot fence) tidak pernah membaca gambar yang sedang ditimpa.
    out2: vk::Image,
    out2_mem: vk::DeviceMemory,
    out2_view: vk::ImageView,
    dummy: vk::Image,
    dummy_mem: vk::DeviceMemory,
    dummy_view: vk::ImageView,
    field: [vk::Image; 3],
    field_mem: [vk::DeviceMemory; 3],
    field_view: [vk::ImageView; 3],
    diff_img: vk::Image,
    diff_mem: vk::DeviceMemory,
    diff_view: vk::ImageView,
    rb: vk::Buffer,
    rb_mem: vk::DeviceMemory,
    rb_ptr: *mut c_void,
    /// Posisi tengah terukur per triple (v49: diukur dari gambar).
    t: f32,
}

impl Chain {
    pub fn new(full_w: u32, full_h: u32) -> Result<Self, String> {
        let ctx = VkContext::create()?;
        unsafe {
            let grid_w = full_w / 8;
            let grid_h = full_h / 8;

            // Sampler LINEAR (quality sampler; beda dengan NEAREST self-test).
            let mut sci = vk::SamplerCreateInfo::default();
            sci.s_type = vk::StructureType::SAMPLER_CREATE_INFO;
            sci.mag_filter = vk::Filter::LINEAR;
            sci.min_filter = vk::Filter::LINEAR;
            sci.mipmap_mode = vk::SamplerMipmapMode::NEAREST;
            sci.address_mode_u = vk::SamplerAddressMode::CLAMP_TO_EDGE;
            sci.address_mode_v = vk::SamplerAddressMode::CLAMP_TO_EDGE;
            sci.address_mode_w = vk::SamplerAddressMode::CLAMP_TO_EDGE;
            let sampler = ctx
                .device
                .create_sampler(&sci, None)
                .map_err(|e| format!("vkCreateSampler (chain) failed ({e:?})"))?;

            // Layout 5 binding: 0,1,3,4 = combined image sampler; 2 = storage.
            let mut binds: [vk::DescriptorSetLayoutBinding; 5] = Default::default();
            for (i, b) in binds.iter_mut().enumerate() {
                b.binding = i as u32;
                b.descriptor_type = if i == 2 {
                    vk::DescriptorType::STORAGE_IMAGE
                } else {
                    vk::DescriptorType::COMBINED_IMAGE_SAMPLER
                };
                b.descriptor_count = 1;
                b.stage_flags = vk::ShaderStageFlags::COMPUTE;
            }
            let mut slci = vk::DescriptorSetLayoutCreateInfo::default();
            slci.s_type = vk::StructureType::DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            slci.binding_count = 5;
            slci.p_bindings = binds.as_ptr();
            let layout = ctx
                .device
                .create_descriptor_set_layout(&slci, None)
                .map_err(|e| format!("vkCreateDescriptorSetLayout (chain) failed ({e:?})"))?;

            // Empat pool, masing-masing satu set (v38: pool pas = gagal alokasi).
            let mut pools: [vk::DescriptorPool; 4] = Default::default();
            let mut sets: [vk::DescriptorSet; 4] = Default::default();
            for i in 0..4usize {
                let mut s0 = vk::DescriptorPoolSize::default();
                s0.ty = vk::DescriptorType::COMBINED_IMAGE_SAMPLER;
                s0.descriptor_count = 8;
                let mut s2 = s0;
                s2.ty = vk::DescriptorType::STORAGE_IMAGE;
                s2.descriptor_count = 4;
                let sizes = [s0, s2];
                let mut dpci = vk::DescriptorPoolCreateInfo::default();
                dpci.s_type = vk::StructureType::DESCRIPTOR_POOL_CREATE_INFO;
                dpci.max_sets = 1;
                dpci.pool_size_count = 2;
                dpci.p_pool_sizes = sizes.as_ptr();
                pools[i] = ctx
                    .device
                    .create_descriptor_pool(&dpci, None)
                    .map_err(|e| format!("vkCreateDescriptorPool (chain {i}) failed ({e:?})"))?;
                let mut dsai = vk::DescriptorSetAllocateInfo::default();
                dsai.s_type = vk::StructureType::DESCRIPTOR_SET_ALLOCATE_INFO;
                dsai.descriptor_pool = pools[i];
                dsai.descriptor_set_count = 1;
                dsai.p_set_layouts = &layout;
                sets[i] = ctx
                    .device
                    .allocate_descriptor_sets(&dsai)
                    .map_err(|e| format!("vkAllocateDescriptorSets (chain {i}) failed ({e:?})"))?
                    .into_iter()
                    .next()
                    .ok_or_else(|| "no descriptor set".to_string())?;
            }

            let mut range = vk::PushConstantRange::default();
            range.stage_flags = vk::ShaderStageFlags::COMPUTE;
            range.offset = 0;
            range.size = 32;
            let ranges = [range];
            let mut plci = vk::PipelineLayoutCreateInfo::default();
            plci.s_type = vk::StructureType::PIPELINE_LAYOUT_CREATE_INFO;
            plci.set_layout_count = 1;
            plci.p_set_layouts = &layout;
            plci.push_constant_range_count = 1;
            plci.p_push_constant_ranges = ranges.as_ptr();
            let pipe_layout = ctx
                .device
                .create_pipeline_layout(&plci, None)
                .map_err(|e| format!("vkCreatePipelineLayout (chain) failed ({e:?})"))?;

            let warp = Self::make_pipeline(&ctx, &pipe_layout, WARP_SPV, "warp")?;
            let tiled = Self::make_pipeline(&ctx, &pipe_layout, TILED_SPV, "tiled")?;
            let diff = Self::make_pipeline(&ctx, &pipe_layout, DIFF_SPV, "diff")?;

            // Gambar helper (alokasi device-local biasa, bukan impor AHB).
            let frame_use = vk::ImageUsageFlags::SAMPLED
                | vk::ImageUsageFlags::STORAGE
                | vk::ImageUsageFlags::TRANSFER_SRC;
            let (out, out_mem, out_view) =
                Self::qual_image(&ctx, full_w, full_h, vk::Format::R16G16B16A16_SFLOAT, frame_use)?;
            let out_sampled = Self::image_view(&ctx, out, vk::Format::R16G16B16A16_SFLOAT)?;
            let (out2, out2_mem, out2_view) =
                Self::qual_image(&ctx, full_w, full_h, vk::Format::R16G16B16A16_SFLOAT, frame_use)?;
            let dummy_use = vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::TRANSFER_DST;
            let (dummy, dummy_mem, dummy_view) =
                Self::qual_image(&ctx, 1, 1, vk::Format::R16G16B16A16_SFLOAT, dummy_use)?;
            let div = [2u32, 4, 8];
            let mut field: [vk::Image; 3] = Default::default();
            let mut field_mem: [vk::DeviceMemory; 3] = Default::default();
            let mut field_view: [vk::ImageView; 3] = Default::default();
            let field_use = vk::ImageUsageFlags::SAMPLED
                | vk::ImageUsageFlags::STORAGE
                | vk::ImageUsageFlags::TRANSFER_DST;
            for i in 0..3usize {
                let (img, mem, view) = Self::qual_image(
                    &ctx,
                    full_w / div[i],
                    full_h / div[i],
                    vk::Format::R16G16_SFLOAT,
                    field_use,
                )?;
                field[i] = img;
                field_mem[i] = mem;
                field_view[i] = view;
            }
            let diff_use = vk::ImageUsageFlags::STORAGE | vk::ImageUsageFlags::TRANSFER_SRC;
            let (diff_img, diff_mem, diff_view) =
                Self::qual_image(&ctx, grid_w, grid_h, vk::Format::R16G16B16A16_SFLOAT, diff_use)?;

            // Readback diff: gridW*gridH piksel RGBA16F + slack.
            let rb_size = (grid_w as u64) * (grid_h as u64) * 8 + 4096;
            let mut bci = vk::BufferCreateInfo::default();
            bci.s_type = vk::StructureType::BUFFER_CREATE_INFO;
            bci.size = rb_size;
            bci.usage = vk::BufferUsageFlags::TRANSFER_DST;
            let rb = ctx
                .device
                .create_buffer(&bci, None)
                .map_err(|e| format!("vkCreateBuffer (chain rb) failed ({e:?})"))?;
            let breq = ctx.device.get_buffer_memory_requirements(rb);
            let mp = ctx.instance.get_physical_device_memory_properties(ctx.phys);
            let mut bai = vk::MemoryAllocateInfo::default();
            bai.s_type = vk::StructureType::MEMORY_ALLOCATE_INFO;
            bai.allocation_size = breq.size;
            bai.memory_type_index = memory_type(
                &mp,
                breq.memory_type_bits,
                vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT,
            );
            let rb_mem = ctx
                .device
                .allocate_memory(&bai, None)
                .map_err(|e| format!("vkAllocateMemory (chain rb) failed ({e:?})"))?;
            ctx.device
                .bind_buffer_memory(rb, rb_mem, 0)
                .map_err(|e| format!("vkBindBufferMemory (chain rb) failed ({e:?})"))?;
            let rb_ptr = ctx
                .device
                .map_memory(rb_mem, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())
                .map_err(|e| format!("vkMapMemory (chain rb) failed ({e:?})"))?;

            // Layout awal: dummy di-clear nol + SHADER_READ_ONLY; out/field/diff
            // ke GENERAL (port akhir qualCreate).
            ctx.device
                .reset_command_buffer(ctx.cb, vk::CommandBufferResetFlags::empty())
                .map_err(|e| format!("vkResetCommandBuffer (chain init) ({e:?})"))?;
            let mut bi = vk::CommandBufferBeginInfo::default();
            bi.s_type = vk::StructureType::COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT;
            ctx.device
                .begin_command_buffer(ctx.cb, &bi)
                .map_err(|e| format!("vkBeginCommandBuffer (chain init) ({e:?})"))?;
            let b = VkContext::image_barrier(
                dummy,
                vk::ImageLayout::UNDEFINED,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::TRANSFER,
                vk::AccessFlags::empty(),
                vk::AccessFlags::TRANSFER_WRITE,
            );
            ctx.device.cmd_pipeline_barrier(
                ctx.cb,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::TRANSFER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[b],
            );
            let zero = vk::ClearColorValue { float32: [0.0; 4] };
            ctx.device.cmd_clear_color_image(
                ctx.cb,
                dummy,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                &zero,
                &[Self::range()],
            );
            let b = VkContext::image_barrier(
                dummy,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                vk::PipelineStageFlags::TRANSFER,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::AccessFlags::TRANSFER_WRITE,
                vk::AccessFlags::SHADER_READ,
            );
            ctx.device.cmd_pipeline_barrier(
                ctx.cb,
                vk::PipelineStageFlags::TRANSFER,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[b],
            );
            for img in std::iter::once(&out)
                .chain(std::iter::once(&out2))
                .chain(field.iter())
                .chain(std::iter::once(&diff_img))
            {
                let b = VkContext::image_barrier(
                    *img,
                    vk::ImageLayout::UNDEFINED,
                    vk::ImageLayout::GENERAL,
                    vk::PipelineStageFlags::TOP_OF_PIPE,
                    vk::PipelineStageFlags::COMPUTE_SHADER,
                    vk::AccessFlags::empty(),
                    vk::AccessFlags::SHADER_READ | vk::AccessFlags::SHADER_WRITE,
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
            ctx.submit_wait()?;

            Ok(Self {
                ctx,
                sampler,
                layout,
                pools,
                sets,
                pipe_layout,
                warp,
                tiled,
                diff,
                full_w,
                full_h,
                grid_w,
                grid_h,
                out,
                out_mem,
                out_view,
                out_sampled,
                out2,
                out2_mem,
                out2_view,
                dummy,
                dummy_mem,
                dummy_view,
                field,
                field_mem,
                field_view,
                diff_img,
                diff_mem,
                diff_view,
                rb,
                rb_mem,
                rb_ptr,
                t: 0.5,
            })
        }
    }

    /// Ukuran frame penuh (keluaran chain) — jalur engine blit.
    pub fn full_w(&self) -> u32 {
        self.full_w
    }

    pub fn full_h(&self) -> u32 {
        self.full_h
    }

    /// Gambar keluaran chain ke-`idx` (720x1600 RGBA16F, layout GENERAL setelah
    /// compute). Double buffer: engine menggilir idx per generasi.
    pub fn out_image(&self, idx: usize) -> vk::Image {
        if idx == 0 {
            self.out
        } else {
            self.out2
        }
    }

    fn range() -> vk::ImageSubresourceRange {
        vk::ImageSubresourceRange {
            aspect_mask: vk::ImageAspectFlags::COLOR,
            base_mip_level: 0,
            level_count: 1,
            base_array_layer: 0,
            layer_count: 1,
        }
    }

    fn make_pipeline(
        ctx: &VkContext,
        pipe_layout: &vk::PipelineLayout,
        spv: &[u8],
        what: &str,
    ) -> Result<vk::Pipeline, String> {
        unsafe {
            let mut smci = vk::ShaderModuleCreateInfo::default();
            smci.s_type = vk::StructureType::SHADER_MODULE_CREATE_INFO;
            smci.code_size = spv.len();
            smci.p_code = std::slice::from_raw_parts(spv.as_ptr() as *const u32, spv.len() / 4)
                .as_ptr();
            let module = ctx
                .device
                .create_shader_module(&smci, None)
                .map_err(|e| format!("vkCreateShaderModule ({what}) failed ({e:?})"))?;
            let mut stage = vk::PipelineShaderStageCreateInfo::default();
            stage.s_type = vk::StructureType::PIPELINE_SHADER_STAGE_CREATE_INFO;
            stage.stage = vk::ShaderStageFlags::COMPUTE;
            stage.module = module;
            stage.p_name = c"main".as_ptr();
            let mut cpci = vk::ComputePipelineCreateInfo::default();
            cpci.s_type = vk::StructureType::COMPUTE_PIPELINE_CREATE_INFO;
            cpci.stage = stage;
            cpci.layout = *pipe_layout;
            let pipe = ctx
                .device
                .create_compute_pipelines(vk::PipelineCache::null(), &[cpci], None)
                .map_err(|e| format!("vkCreateComputePipelines ({what}) failed ({e:?})"))?
                .into_iter()
                .next()
                .ok_or_else(|| "no pipeline".to_string())?;
            ctx.device.destroy_shader_module(module, None);
            Ok(pipe)
        }
    }

    fn qual_image(
        ctx: &VkContext,
        w: u32,
        h: u32,
        format: vk::Format,
        usage: vk::ImageUsageFlags,
    ) -> Result<(vk::Image, vk::DeviceMemory, vk::ImageView), String> {
        unsafe {
            let mut ici = vk::ImageCreateInfo::default();
            ici.s_type = vk::StructureType::IMAGE_CREATE_INFO;
            ici.image_type = vk::ImageType::TYPE_2D;
            ici.format = format;
            ici.extent = vk::Extent3D { width: w, height: h, depth: 1 };
            ici.mip_levels = 1;
            ici.array_layers = 1;
            ici.samples = vk::SampleCountFlags::TYPE_1;
            ici.tiling = vk::ImageTiling::OPTIMAL;
            ici.usage = usage;
            ici.sharing_mode = vk::SharingMode::EXCLUSIVE;
            ici.initial_layout = vk::ImageLayout::UNDEFINED;
            let image = ctx
                .device
                .create_image(&ici, None)
                .map_err(|e| format!("vkCreateImage (chain {w}x{h}) failed ({e:?})"))?;
            let req = ctx.device.get_image_memory_requirements(image);
            let mp = ctx.instance.get_physical_device_memory_properties(ctx.phys);
            let mut ai = vk::MemoryAllocateInfo::default();
            ai.s_type = vk::StructureType::MEMORY_ALLOCATE_INFO;
            ai.allocation_size = req.size;
            ai.memory_type_index =
                memory_type(&mp, req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL);
            let mem = ctx
                .device
                .allocate_memory(&ai, None)
                .map_err(|e| format!("vkAllocateMemory (chain) failed ({e:?})"))?;
            ctx.device
                .bind_image_memory(image, mem, 0)
                .map_err(|e| format!("vkBindImageMemory (chain) failed ({e:?})"))?;
            let view = Self::image_view(ctx, image, format)?;
            Ok((image, mem, view))
        }
    }

    fn image_view(ctx: &VkContext, image: vk::Image, format: vk::Format) -> Result<vk::ImageView, String> {
        unsafe {
            let mut vci = vk::ImageViewCreateInfo::default();
            vci.s_type = vk::StructureType::IMAGE_VIEW_CREATE_INFO;
            vci.image = image;
            vci.view_type = vk::ImageViewType::TYPE_2D;
            vci.format = format;
            vci.subresource_range = Self::range();
            ctx.device
                .create_image_view(&vci, None)
                .map_err(|e| format!("vkCreateImageView (chain) failed ({e:?})"))
        }
    }

    /// qualWrite (vkbench.cpp:2049): binding 0..4 = {s0, s1, storage, s3, s4}.
    fn write_set(
        &self,
        set: vk::DescriptorSet,
        s0: vk::ImageView,
        s1: vk::ImageView,
        storage: vk::ImageView,
        s3: vk::ImageView,
        s4: vk::ImageView,
    ) {
        unsafe {
            let ro = vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL;
            let infos = [
                vk::DescriptorImageInfo { sampler: self.sampler, image_view: s0, image_layout: ro },
                vk::DescriptorImageInfo { sampler: self.sampler, image_view: s1, image_layout: ro },
                vk::DescriptorImageInfo {
                    sampler: vk::Sampler::null(),
                    image_view: storage,
                    image_layout: vk::ImageLayout::GENERAL,
                },
                vk::DescriptorImageInfo { sampler: self.sampler, image_view: s3, image_layout: ro },
                vk::DescriptorImageInfo { sampler: self.sampler, image_view: s4, image_layout: ro },
            ];
            let mut writes: [vk::WriteDescriptorSet; 5] = Default::default();
            for (i, w) in writes.iter_mut().enumerate() {
                w.s_type = vk::StructureType::WRITE_DESCRIPTOR_SET;
                w.dst_set = set;
                w.dst_binding = i as u32;
                w.descriptor_count = 1;
                w.descriptor_type = if i == 2 {
                    vk::DescriptorType::STORAGE_IMAGE
                } else {
                    vk::DescriptorType::COMBINED_IMAGE_SAMPLER
                };
                w.p_image_info = &infos[i];
            }
            self.ctx.device.update_descriptor_sets(&writes, &[]);
        }
    }

    /// qualRecord (vkbench.cpp:2072): bind pipeline+set, push 32 byte, dispatch.
    fn record_pass(&self, pipe: vk::Pipeline, set: vk::DescriptorSet, gw: u32, gh: u32, radius: i32, mode: i32, taps: i32) {
        unsafe {
            let ctx = &self.ctx;
            ctx.device
                .cmd_bind_pipeline(ctx.cb, vk::PipelineBindPoint::COMPUTE, pipe);
            ctx.device.cmd_bind_descriptor_sets(
                ctx.cb,
                vk::PipelineBindPoint::COMPUTE,
                self.pipe_layout,
                0,
                &[set],
                &[],
            );
            let push = Push {
                full_w: self.full_w as f32,
                full_h: self.full_h as f32,
                grid_w: gw as f32,
                grid_h: gh as f32,
                t: self.t,
                radius,
                mode,
                taps,
            };
            let bytes: &[u8] =
                std::slice::from_raw_parts((&push as *const Push) as *const u8, 32);
            ctx.device.cmd_push_constants(
                ctx.cb,
                self.pipe_layout,
                vk::ShaderStageFlags::COMPUTE,
                0,
                bytes,
            );
            ctx.device.cmd_dispatch(ctx.cb, (gw + 7) / 8, (gh + 7) / 8, 1);
        }
    }

    /// passBarrier (vkbench.cpp:309): tulisan pass ini terbaca pass berikutnya.
    fn pass_barrier(&self) {
        unsafe {
            let mut mb = vk::MemoryBarrier::default();
            mb.s_type = vk::StructureType::MEMORY_BARRIER;
            mb.src_access_mask = vk::AccessFlags::SHADER_WRITE;
            mb.dst_access_mask = vk::AccessFlags::SHADER_READ
                | vk::AccessFlags::SHADER_WRITE
                | vk::AccessFlags::TRANSFER_READ;
            self.ctx.device.cmd_pipeline_barrier(
                self.ctx.cb,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::PipelineStageFlags::COMPUTE_SHADER | vk::PipelineStageFlags::TRANSFER,
                vk::DependencyFlags::empty(),
                &[mb],
                &[],
                &[],
            );
        }
    }

    /// qualDiff (vkbench.cpp:2133): mean |gen - real| per channel, 0..1.
    fn diff(&mut self, gen: vk::ImageView, real: vk::ImageView) -> Result<f64, String> {
        self.write_set(
            self.sets[3],
            gen,
            real,
            self.diff_view,
            self.dummy_view,
            self.dummy_view,
        );
        unsafe {
            let ctx = &self.ctx;
            ctx.device
                .reset_command_buffer(ctx.cb, vk::CommandBufferResetFlags::empty())
                .map_err(|e| format!("vkResetCommandBuffer (diff) ({e:?})"))?;
            let mut bi = vk::CommandBufferBeginInfo::default();
            bi.s_type = vk::StructureType::COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT;
            ctx.device
                .begin_command_buffer(ctx.cb, &bi)
                .map_err(|e| format!("vkBeginCommandBuffer (diff) ({e:?})"))?;
            self.record_pass(self.diff, self.sets[3], self.grid_w, self.grid_h, 0, 0, 0);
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
                image_extent: vk::Extent3D { width: self.grid_w, height: self.grid_h, depth: 1 },
            };
            ctx.device.cmd_copy_image_to_buffer(
                ctx.cb,
                self.diff_img,
                vk::ImageLayout::GENERAL,
                self.rb,
                &[region],
            );
            ctx.submit_wait()?;
        }
        let h = self.rb_ptr as *const u16;
        let cells = (self.grid_w * self.grid_h) as usize;
        let mut sum = 0f64;
        for i in 0..cells {
            sum += crate::ffi::half_to_float(unsafe { *h.add(i * 4) }) as f64;
        }
        Ok(if cells > 0 { sum / cells as f64 } else { 0.0 })
    }

    /// Rekam satu submit varian (reset+begin+pass+end). Fade = tanpa search.
    fn record_variant(&self, fade: bool) -> Result<(), String> {
        unsafe {
            let ctx = &self.ctx;
            ctx.device
                .reset_command_buffer(ctx.cb, vk::CommandBufferResetFlags::empty())
                .map_err(|e| format!("vkResetCommandBuffer (chain) ({e:?})"))?;
            let mut bi = vk::CommandBufferBeginInfo::default();
            bi.s_type = vk::StructureType::COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT;
            ctx.device
                .begin_command_buffer(ctx.cb, &bi)
                .map_err(|e| format!("vkBeginCommandBuffer (chain) ({e:?})"))?;
            if !fade {
                // search: grid 1/4, radius 1, mode 0, taps 1 (kPlans[3]).
                let fw = self.full_w / 4;
                let fh = self.full_h / 4;
                self.record_pass(self.tiled, self.sets[0], fw, fh, 1, 0, 1);
                self.pass_barrier();
            }
            // warp penuh.
            self.record_pass(self.warp, self.sets[1], self.full_w, self.full_h, 0, 0, 1);
            ctx.device
                .end_command_buffer(ctx.cb)
                .map_err(|e| format!("vkEndCommandBuffer (chain) ({e:?})"))?;
            Ok(())
        }
    }

    /// Satu varian: tulis descriptor; image run (tanpa waktu); `frames` submit
    /// berwaktu (3 pertama dibuang, port qualRun); diff terhadap B.
    /// Mengembalikan (error, times µs).
    fn run_variant(
        &mut self,
        fade: bool,
        a: &ImportedAhb,
        b: &ImportedAhb,
        c: &ImportedAhb,
        frames: i32,
    ) -> Result<(f64, Vec<i32>), String> {
        // set0 search: {A, C, field 1/4, dummy, dummy}
        self.write_set(
            self.sets[0],
            a.view,
            c.view,
            self.field_view[1],
            self.dummy_view,
            self.dummy_view,
        );
        // set1 warp: {A, C, out, dummy, field 1/4 (fade: dummy = offset nol)}
        let s4 = if fade { self.dummy_view } else { self.field_view[1] };
        self.write_set(
            self.sets[1],
            a.view,
            c.view,
            self.out_view,
            self.dummy_view,
            s4,
        );

        // Image run tanpa waktu.
        self.record_variant(fade)?;
        self.ctx.submit_wait()?;

        let mut times: Vec<i32> = Vec::new();
        for i in 0..frames.max(0) {
            self.record_variant(fade)?;
            let t0 = Instant::now();
            self.ctx.submit_only()?;
            if i >= 3 {
                times.push(t0.elapsed().as_micros() as i32);
            }
        }
        let err = self.diff(self.out_sampled, b.view)?;
        Ok((err, times))
    }

    /// Hasilkan satu frame dari pasangan (A, B) pada waktu t — jalur engine
    /// (Task 6): barrier impor, tulis descriptor search+warp, rekam, submit
    /// blocking. Tanpa impor/diff/timing (self-test memakai `run`).
    pub fn generate_pair(
        &mut self,
        a: &ImportedAhb,
        b: &ImportedAhb,
        t: f32,
        out_idx: usize,
    ) -> Result<(), String> {
        self.t = t;
        unsafe {
            let ctx = &self.ctx;
            // Barrier kedua impor ke SHADER_READ_ONLY (satu submit).
            ctx.device
                .reset_command_buffer(ctx.cb, vk::CommandBufferResetFlags::empty())
                .map_err(|e| format!("vkResetCommandBuffer (gen) ({e:?})"))?;
            let mut bi = vk::CommandBufferBeginInfo::default();
            bi.s_type = vk::StructureType::COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT;
            ctx.device
                .begin_command_buffer(ctx.cb, &bi)
                .map_err(|e| format!("vkBeginCommandBuffer (gen) ({e:?})"))?;
            for imp in [a, b] {
                let bar = VkContext::image_barrier(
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
                    &[bar],
                );
            }
            ctx.submit_wait()?;

            // Descriptor: set0 search {A, B, field 1/4}; set1 warp {A, B, out,
            // dummy, field 1/4} — plan one level r1 (kPlans[3]).
            self.write_set(
                self.sets[0],
                a.view,
                b.view,
                self.field_view[1],
                self.dummy_view,
                self.dummy_view,
            );
            let out_view = if out_idx == 0 { self.out_view } else { self.out2_view };
            self.write_set(
                self.sets[1],
                a.view,
                b.view,
                out_view,
                self.dummy_view,
                self.field_view[1],
            );
            self.record_variant(false)?;
            ctx.submit_wait()?;
            Ok(())
        }
    }

    /// Satu triple: impor A,B,C; barrier; motion/t terukur; chain + fade;
    /// diff terhadap B; cleanup. m = {motion, err_chain, err_fade, t};
    /// cost = {chain_p50, chain_p95, fade_p50, fade_p95} µs.
    /// Return 0 = ok; -1 galat umum; -2 format eksternal.
    pub fn run(
        &mut self,
        a: *mut AHardwareBuffer,
        b: *mut AHardwareBuffer,
        c: *mut AHardwareBuffer,
        frames: i32,
        cost: &mut [i32; 4],
        m: &mut [f32; 4],
    ) -> i32 {
        // Impor tiga capture (SAMPLED, tanpa salin).
        let mut slots: [Option<ImportedAhb>; 3] = [None, None, None];
        let fail = |code: i32, slots: &mut [Option<ImportedAhb>; 3]| {
            for imp in slots.iter_mut().flatten() {
                ahb::destroy_imported(&self.ctx, *imp);
            }
            code
        };
        for (slot, buf) in slots.iter_mut().zip([a, b, c].into_iter()) {
            let d = ahb::describe(buf);
            let (fmt, alloc, bits, external) = match ahb::get_props(&self.ctx, buf) {
                Ok(v) => v,
                Err(e) => {
                    selftest::set_last_error(&e);
                    return fail(-1, &mut slots);
                }
            };
            if fmt == vk::Format::UNDEFINED {
                selftest::set_last_error(&format!(
                    "external format ({external}) needs VkExternalFormatANDROID"
                ));
                return fail(-2, &mut slots);
            }
            match ahb::import_image(
                &self.ctx,
                buf,
                fmt,
                &d,
                alloc,
                bits,
                vk::ImageUsageFlags::SAMPLED,
            ) {
                Ok(imp) => *slot = Some(imp),
                Err(e) => {
                    selftest::set_last_error(&e);
                    return fail(-1, &mut slots);
                }
            }
        }
        let imps: [ImportedAhb; 3] = [
            slots[0].unwrap(),
            slots[1].unwrap(),
            slots[2].unwrap(),
        ];

        // Transisi ketiga impor ke SHADER_READ_ONLY (satu submit).
        {
            let ctx = &self.ctx;
            let barrier_result = unsafe {
                ctx.device
                    .reset_command_buffer(ctx.cb, vk::CommandBufferResetFlags::empty())
                    .map_err(|e| format!("vkResetCommandBuffer (imports) ({e:?})"))
                    .and_then(|_| {
                        let mut bi = vk::CommandBufferBeginInfo::default();
                        bi.s_type = vk::StructureType::COMMAND_BUFFER_BEGIN_INFO;
                        bi.flags = vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT;
                        ctx.device
                            .begin_command_buffer(ctx.cb, &bi)
                            .map_err(|e| format!("vkBeginCommandBuffer (imports) ({e:?})"))
                    })
                    .and_then(|_| {
                        for imp in imps.iter() {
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
                        Ok(())
                    })
                    .and_then(|_| ctx.submit_wait())
            };
            if let Err(e) = barrier_result {
                selftest::set_last_error(&e);
                for imp in imps {
                    ahb::destroy_imported(&self.ctx, imp);
                }
                return -1;
            }
        }

        // motion = |C-A|, middle = |B-A|, t terukur (v49).
        let motion = match self.diff(imps[2].view, imps[0].view) {
            Ok(v) => v,
            Err(e) => {
                selftest::set_last_error(&e);
                for imp in imps {
                    ahb::destroy_imported(&self.ctx, imp);
                }
                return -1;
            }
        };
        let middle = match self.diff(imps[1].view, imps[0].view) {
            Ok(v) => v,
            Err(e) => {
                selftest::set_last_error(&e);
                for imp in imps {
                    ahb::destroy_imported(&self.ctx, imp);
                }
                return -1;
            }
        };
        let t = if motion > 1e-6 { middle / motion } else { 0.5 };
        let t = t.clamp(0.05, 0.95);
        self.t = t as f32;

        // Chain (one level r1) lalu cross-fade, masing-masing dengan diff.
        let (err_chain, chain_times) =
            match self.run_variant(false, &imps[0], &imps[1], &imps[2], frames) {
                Ok(v) => v,
                Err(e) => {
                    selftest::set_last_error(&e);
                    for imp in imps {
                        ahb::destroy_imported(&self.ctx, imp);
                    }
                    return -1;
                }
            };
        let (err_fade, fade_times) =
            match self.run_variant(true, &imps[0], &imps[1], &imps[2], frames) {
                Ok(v) => v,
                Err(e) => {
                    selftest::set_last_error(&e);
                    for imp in imps {
                        ahb::destroy_imported(&self.ctx, imp);
                    }
                    return -1;
                }
            };
        for imp in imps {
            ahb::destroy_imported(&self.ctx, imp);
        }

        cost[0] = percentile(&chain_times, 0.50);
        cost[1] = percentile(&chain_times, 0.95);
        cost[2] = percentile(&fade_times, 0.50);
        cost[3] = percentile(&fade_times, 0.95);
        m[0] = motion as f32;
        m[1] = err_chain as f32;
        m[2] = err_fade as f32;
        m[3] = t as f32;
        0
    }
}

impl Drop for Chain {
    fn drop(&mut self) {
        unsafe {
            let ctx = &self.ctx;
            let _ = ctx.device.device_wait_idle();
            for i in 0..3 {
                let _ = ctx.device.destroy_image_view(self.field_view[i], None);
                let _ = ctx.device.destroy_image(self.field[i], None);
                let _ = ctx.device.free_memory(self.field_mem[i], None);
            }
            let _ = ctx.device.destroy_image_view(self.out_sampled, None);
            let _ = ctx.device.destroy_image_view(self.out_view, None);
            let _ = ctx.device.destroy_image(self.out, None);
            let _ = ctx.device.free_memory(self.out_mem, None);
            let _ = ctx.device.destroy_image_view(self.out2_view, None);
            let _ = ctx.device.destroy_image(self.out2, None);
            let _ = ctx.device.free_memory(self.out2_mem, None);
            let _ = ctx.device.destroy_image_view(self.dummy_view, None);
            let _ = ctx.device.destroy_image(self.dummy, None);
            let _ = ctx.device.free_memory(self.dummy_mem, None);
            let _ = ctx.device.destroy_image_view(self.diff_view, None);
            let _ = ctx.device.destroy_image(self.diff_img, None);
            let _ = ctx.device.free_memory(self.diff_mem, None);
            if !self.rb_ptr.is_null() {
                let _ = ctx.device.unmap_memory(self.rb_mem);
            }
            let _ = ctx.device.destroy_buffer(self.rb, None);
            let _ = ctx.device.free_memory(self.rb_mem, None);
            for p in self.pools {
                let _ = ctx.device.destroy_descriptor_pool(p, None);
            }
            for pipe in [self.warp, self.tiled, self.diff] {
                let _ = ctx.device.destroy_pipeline(pipe, None);
            }
            let _ = ctx.device.destroy_pipeline_layout(self.pipe_layout, None);
            let _ = ctx.device.destroy_descriptor_set_layout(self.layout, None);
            let _ = ctx.device.destroy_sampler(self.sampler, None);
        }
    }
}