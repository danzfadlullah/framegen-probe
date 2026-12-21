//! Konteks Vulkan engine — Task 3: offscreen untuk self-test impor AHB.
//! Port dari struct `Ahb` + `ahbCreate` (vkbench.cpp:918-1207) dan helper
//! `memoryType` (vkbench.cpp:146) / `barrierTo` (vkbench.cpp:192).
//! Task 6 memperluas file ini dengan swapchain + chain engine.

use ash::{vk, Device as AshDevice, Entry, Instance as AshInstance};
use std::ffi::{c_void, CStr};

/// vkGetAndroidHardwareBufferPropertiesANDROID — dimuat via device proc addr
/// (tidak ada di API bertipe ash 0.38). VkResult mentah: 0 = VK_SUCCESS.
/// Pointer sengaja `*mut c_void` agar bebas lifetime struct ash.
pub type FnGetAhbProps = unsafe extern "system" fn(
    device: vk::Device,
    buffer: *const c_void,
    p_props: *mut c_void,
) -> i32;

/// Blok push 32 byte — identik dengan `struct Push` vkbench.cpp:49 dan shader.
#[repr(C)]
#[derive(Copy, Clone, Default)]
pub struct Push {
    pub full_w: f32,
    pub full_h: f32,
    pub grid_w: f32,
    pub grid_h: f32,
    pub t: f32,
    pub radius: i32,
    pub mode: i32,
    pub taps: i32,
}

const _: () = assert!(std::mem::size_of::<Push>() == 32);

/// Pilih index memory type: bit cocok + properti yang diminta terpenuhi
/// (port memoryType, vkbench.cpp:146).
pub fn memory_type(
    mp: &vk::PhysicalDeviceMemoryProperties,
    bits: u32,
    want: vk::MemoryPropertyFlags,
) -> u32 {
    for i in 0..mp.memory_type_count {
        if (bits & (1 << i)) != 0
            && (mp.memory_types[i as usize].property_flags & want) == want
        {
            return i;
        }
    }
    0
}

const AHB_EXT: &CStr =
    c"VK_ANDROID_external_memory_android_hardware_buffer";

/// Bit handle type AHB — ash 0.38 tidak punya konstanta bernama untuk bit ini
/// dan tidak ada konstruktor dari bit mentah; struct-nya #[repr(transparent)]
/// atas satu field integer. Nilai dari vulkan_core.h NDK r28: 0x00000400.
pub fn ahb_handle_bit() -> vk::ExternalMemoryHandleTypeFlags {
    unsafe { std::mem::transmute::<u32, vk::ExternalMemoryHandleTypeFlags>(0x400) }
}

static AHB_SPV: &[u8] =
    include_bytes!("../../app/src/main/cpp/shaders/lsfg_ahb.spv");

pub struct VkContext {
    pub entry: Entry,
    pub instance: AshInstance,
    pub phys: vk::PhysicalDevice,
    pub props: vk::PhysicalDeviceProperties,
    pub device: AshDevice,
    pub queue: vk::Queue,
    pub family: u32,
    pub pool: vk::CommandPool,
    pub cb: vk::CommandBuffer,
    pub fence: vk::Fence,
    pub sampler: vk::Sampler,
    pub layout: vk::DescriptorSetLayout,
    pub desc_pool: vk::DescriptorPool,
    pub set: vk::DescriptorSet,
    pub pipe_layout: vk::PipelineLayout,
    pub pipe: vk::Pipeline,
    /// Gambar 4x1 RGBA16F penerima hasil sampling shader (port `Ahb::out`).
    pub out: vk::Image,
    pub out_mem: vk::DeviceMemory,
    pub out_view: vk::ImageView,
    /// Buffer readback host-visible (port `Ahb::rb`, 64 byte).
    pub rb: vk::Buffer,
    pub rb_mem: vk::DeviceMemory,
    pub rb_ptr: *mut c_void,
    pub get_ahb_props: FnGetAhbProps,
    pub ahb_ext: bool,
}

// Disiplin: satu thread memakai konteks pada satu waktu. Task 7 (init di thread
// binder, push dari thread capture) membutuhkan Send.
unsafe impl Send for VkContext {}

impl VkContext {
    pub fn create() -> Result<Self, String> {
        unsafe {
            // Simbol dari libvulkan.so yang ditautkan build.rs (Entry::linked).
            let entry = Entry::linked();

            let mut app_info = vk::ApplicationInfo::default();
            app_info.s_type = vk::StructureType::APPLICATION_INFO;
            app_info.p_application_name = c"FrameGenEngine".as_ptr();
            app_info.application_version = 62;
            app_info.p_engine_name = c"FrameGenProbe".as_ptr();
            app_info.engine_version = 62;
            app_info.api_version = vk::API_VERSION_1_1;

            let mut ici = vk::InstanceCreateInfo::default();
            ici.s_type = vk::StructureType::INSTANCE_CREATE_INFO;
            ici.p_application_info = &app_info;
            // Ekstensi instance selalu diaktifkan: engine (Task 6) butuh surface
            // Android + swapchain; offscreen (self-test) mengabaikannya tanpa rugi.
            let inst_exts: [*const std::os::raw::c_char; 2] =
                [c"VK_KHR_surface".as_ptr(), c"VK_KHR_android_surface".as_ptr()];
            ici.enabled_extension_count = inst_exts.len() as u32;
            ici.pp_enabled_extension_names = inst_exts.as_ptr();

            let instance = entry
                .create_instance(&ici, None)
                .map_err(|e| format!("vkCreateInstance failed ({e:?})"))?;

            let phys = instance
                .enumerate_physical_devices()
                .map_err(|e| format!("vkEnumeratePhysicalDevices failed ({e:?})"))?
                .into_iter()
                .next()
                .ok_or_else(|| "no Vulkan device".to_string())?;

            // Family antrian COMPUTE (self-test offscreen; engine Task 6 menambah
            // syarat swapchain — spec).
            let qf = instance.get_physical_device_queue_family_properties(phys);
            let family = qf
                .iter()
                .position(|q| q.queue_flags.contains(vk::QueueFlags::COMPUTE))
                .ok_or_else(|| "no compute queue family".to_string())?
                as u32;

            // Ekstensi device: impor AHardwareBuffer.
            let exts = instance
                .enumerate_device_extension_properties(phys)
                .map_err(|e| format!("enumerate_device_extension_properties ({e:?})"))?;
            let ahb_ext = exts
                .iter()
                .any(|e| CStr::from_ptr(e.extension_name.as_ptr()) == AHB_EXT);
            if !ahb_ext {
                instance.destroy_instance(None);
                return Err(
                    "device extension VK_ANDROID_external_memory_android_hardware_buffer is missing"
                        .to_string(),
                );
            }

            let mut qci = vk::DeviceQueueCreateInfo::default();
            qci.s_type = vk::StructureType::DEVICE_QUEUE_CREATE_INFO;
            qci.queue_family_index = family;
            qci.queue_count = 1;
            let prio = 1.0f32;
            qci.p_queue_priorities = &prio;

            // Swapchain selalu; AHB bila tersedia (engine butuh keduanya).
            let dev_exts: [*const std::os::raw::c_char; 2] =
                [c"VK_KHR_swapchain".as_ptr(), AHB_EXT.as_ptr()];
            let dev_ext_count = if ahb_ext { 2 } else { 1 };
            let mut dci = vk::DeviceCreateInfo::default();
            dci.s_type = vk::StructureType::DEVICE_CREATE_INFO;
            dci.queue_create_info_count = 1;
            dci.p_queue_create_infos = &qci;
            dci.enabled_extension_count = dev_ext_count;
            dci.pp_enabled_extension_names = dev_exts.as_ptr();

            let device = instance
                .create_device(phys, &dci, None)
                .map_err(|e| format!("vkCreateDevice failed ({e:?})"))?;
            let queue = device.get_device_queue(family, 0);

            let pfn = instance.get_device_proc_addr(
                device.handle(),
                c"vkGetAndroidHardwareBufferPropertiesANDROID".as_ptr(),
            );
            let get_ahb_props = match pfn {
                Some(p) => std::mem::transmute(p),
                None => {
                    device.destroy_device(None);
                    instance.destroy_instance(None);
                    return Err("vkGetAndroidHardwareBufferPropertiesANDROID missing".to_string());
                }
            };

            let mut pci = vk::CommandPoolCreateInfo::default();
            pci.s_type = vk::StructureType::COMMAND_POOL_CREATE_INFO;
            pci.flags = vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER;
            pci.queue_family_index = family;
            let pool = device
                .create_command_pool(&pci, None)
                .map_err(|e| format!("vkCreateCommandPool failed ({e:?})"))?;

            let mut cai = vk::CommandBufferAllocateInfo::default();
            cai.s_type = vk::StructureType::COMMAND_BUFFER_ALLOCATE_INFO;
            cai.command_pool = pool;
            cai.level = vk::CommandBufferLevel::PRIMARY;
            cai.command_buffer_count = 1;
            let cb = device
                .allocate_command_buffers(&cai)
                .map_err(|e| format!("vkAllocateCommandBuffers failed ({e:?})"))?
                .into_iter()
                .next()
                .ok_or_else(|| "no command buffer".to_string())?;

            let mut fci = vk::FenceCreateInfo::default();
            fci.s_type = vk::StructureType::FENCE_CREATE_INFO;
            let fence = device
                .create_fence(&fci, None)
                .map_err(|e| format!("vkCreateFence failed ({e:?})"))?;

            let mut sci = vk::SamplerCreateInfo::default();
            sci.s_type = vk::StructureType::SAMPLER_CREATE_INFO;
            sci.mag_filter = vk::Filter::NEAREST;
            sci.min_filter = vk::Filter::NEAREST;
            sci.mipmap_mode = vk::SamplerMipmapMode::NEAREST;
            sci.address_mode_u = vk::SamplerAddressMode::CLAMP_TO_EDGE;
            sci.address_mode_v = vk::SamplerAddressMode::CLAMP_TO_EDGE;
            sci.address_mode_w = vk::SamplerAddressMode::CLAMP_TO_EDGE;
            let sampler = device
                .create_sampler(&sci, None)
                .map_err(|e| format!("vkCreateSampler failed ({e:?})"))?;

            // Descriptor: binding 0 = combined image sampler (sumber),
            // binding 2 = storage image (keluaran shader) — sama dengan Ahb.
            let mut b0 = vk::DescriptorSetLayoutBinding::default();
            b0.binding = 0;
            b0.descriptor_type = vk::DescriptorType::COMBINED_IMAGE_SAMPLER;
            b0.descriptor_count = 1;
            b0.stage_flags = vk::ShaderStageFlags::COMPUTE;
            let mut b2 = b0;
            b2.binding = 2;
            b2.descriptor_type = vk::DescriptorType::STORAGE_IMAGE;
            let binds = [b0, b2];

            let mut slci = vk::DescriptorSetLayoutCreateInfo::default();
            slci.s_type = vk::StructureType::DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            slci.binding_count = 2;
            slci.p_bindings = binds.as_ptr();
            let layout = device
                .create_descriptor_set_layout(&slci, None)
                .map_err(|e| format!("vkCreateDescriptorSetLayout failed ({e:?})"))?;

            let mut size0 = vk::DescriptorPoolSize::default();
            size0.ty = vk::DescriptorType::COMBINED_IMAGE_SAMPLER;
            size0.descriptor_count = 4;
            let mut size2 = size0;
            size2.ty = vk::DescriptorType::STORAGE_IMAGE;
            let sizes = [size0, size2];

            let mut dpci = vk::DescriptorPoolCreateInfo::default();
            dpci.s_type = vk::StructureType::DESCRIPTOR_POOL_CREATE_INFO;
            dpci.max_sets = 1;
            dpci.pool_size_count = 2;
            dpci.p_pool_sizes = sizes.as_ptr();
            let desc_pool = device
                .create_descriptor_pool(&dpci, None)
                .map_err(|e| format!("vkCreateDescriptorPool failed ({e:?})"))?;

            let mut dsai = vk::DescriptorSetAllocateInfo::default();
            dsai.s_type = vk::StructureType::DESCRIPTOR_SET_ALLOCATE_INFO;
            dsai.descriptor_pool = desc_pool;
            dsai.descriptor_set_count = 1;
            dsai.p_set_layouts = &layout;
            let set = device
                .allocate_descriptor_sets(&dsai)
                .map_err(|e| format!("vkAllocateDescriptorSets failed ({e:?})"))?
                .into_iter()
                .next()
                .ok_or_else(|| "no descriptor set".to_string())?;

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
            let pipe_layout = device
                .create_pipeline_layout(&plci, None)
                .map_err(|e| format!("vkCreatePipelineLayout failed ({e:?})"))?;

            let mut smci = vk::ShaderModuleCreateInfo::default();
            smci.s_type = vk::StructureType::SHADER_MODULE_CREATE_INFO;
            smci.code_size = AHB_SPV.len();
            smci.p_code =
                std::slice::from_raw_parts(AHB_SPV.as_ptr() as *const u32, AHB_SPV.len() / 4)
                    .as_ptr();
            let module = device
                .create_shader_module(&smci, None)
                .map_err(|e| format!("vkCreateShaderModule failed ({e:?})"))?;

            let mut stage = vk::PipelineShaderStageCreateInfo::default();
            stage.s_type = vk::StructureType::PIPELINE_SHADER_STAGE_CREATE_INFO;
            stage.stage = vk::ShaderStageFlags::COMPUTE;
            stage.module = module;
            stage.p_name = c"main".as_ptr();

            let mut cpci = vk::ComputePipelineCreateInfo::default();
            cpci.s_type = vk::StructureType::COMPUTE_PIPELINE_CREATE_INFO;
            cpci.stage = stage;
            cpci.layout = pipe_layout;
            let pipe = device
                .create_compute_pipelines(vk::PipelineCache::null(), &[cpci], None)
                .map_err(|e| format!("vkCreateComputePipelines failed ({e:?})"))?
                .into_iter()
                .next()
                .ok_or_else(|| "no pipeline".to_string())?;
            device.destroy_shader_module(module, None);

            // Gambar keluaran 4x1 RGBA16F (usage STORAGE | TRANSFER_SRC).
            let mp = instance.get_physical_device_memory_properties(phys);
            let mut ici2 = vk::ImageCreateInfo::default();
            ici2.s_type = vk::StructureType::IMAGE_CREATE_INFO;
            ici2.image_type = vk::ImageType::TYPE_2D;
            ici2.format = vk::Format::R16G16B16A16_SFLOAT;
            ici2.extent = vk::Extent3D { width: 4, height: 1, depth: 1 };
            ici2.mip_levels = 1;
            ici2.array_layers = 1;
            ici2.samples = vk::SampleCountFlags::TYPE_1;
            ici2.tiling = vk::ImageTiling::OPTIMAL;
            ici2.usage = vk::ImageUsageFlags::STORAGE | vk::ImageUsageFlags::TRANSFER_SRC;
            ici2.initial_layout = vk::ImageLayout::UNDEFINED;
            let out = device
                .create_image(&ici2, None)
                .map_err(|e| format!("vkCreateImage (out) failed ({e:?})"))?;

            let req = device.get_image_memory_requirements(out);
            let mut ai = vk::MemoryAllocateInfo::default();
            ai.s_type = vk::StructureType::MEMORY_ALLOCATE_INFO;
            ai.allocation_size = req.size;
            ai.memory_type_index = memory_type(
                &mp,
                req.memory_type_bits,
                vk::MemoryPropertyFlags::DEVICE_LOCAL,
            );
            let out_mem = device
                .allocate_memory(&ai, None)
                .map_err(|e| format!("vkAllocateMemory (out) failed ({e:?})"))?;
            device
                .bind_image_memory(out, out_mem, 0)
                .map_err(|e| format!("vkBindImageMemory (out) failed ({e:?})"))?;

            let mut vci = vk::ImageViewCreateInfo::default();
            vci.s_type = vk::StructureType::IMAGE_VIEW_CREATE_INFO;
            vci.image = out;
            vci.view_type = vk::ImageViewType::TYPE_2D;
            vci.format = vk::Format::R16G16B16A16_SFLOAT;
            vci.subresource_range = vk::ImageSubresourceRange {
                aspect_mask: vk::ImageAspectFlags::COLOR,
                base_mip_level: 0,
                level_count: 1,
                base_array_layer: 0,
                layer_count: 1,
            };
            let out_view = device
                .create_image_view(&vci, None)
                .map_err(|e| format!("vkCreateImageView (out) failed ({e:?})"))?;

            let info = vk::DescriptorImageInfo {
                sampler: vk::Sampler::null(),
                image_view: out_view,
                image_layout: vk::ImageLayout::GENERAL,
            };
            let mut w = vk::WriteDescriptorSet::default();
            w.s_type = vk::StructureType::WRITE_DESCRIPTOR_SET;
            w.dst_set = set;
            w.dst_binding = 2;
            w.descriptor_count = 1;
            w.descriptor_type = vk::DescriptorType::STORAGE_IMAGE;
            w.p_image_info = &info;
            device.update_descriptor_sets(&[w], &[]);

            // Buffer readback 64 byte, host visible + coherent.
            let mut bci = vk::BufferCreateInfo::default();
            bci.s_type = vk::StructureType::BUFFER_CREATE_INFO;
            bci.size = 64;
            bci.usage = vk::BufferUsageFlags::TRANSFER_DST;
            let rb = device
                .create_buffer(&bci, None)
                .map_err(|e| format!("vkCreateBuffer (rb) failed ({e:?})"))?;
            let breq = device.get_buffer_memory_requirements(rb);
            let mut bai = vk::MemoryAllocateInfo::default();
            bai.s_type = vk::StructureType::MEMORY_ALLOCATE_INFO;
            bai.allocation_size = breq.size;
            bai.memory_type_index = memory_type(
                &mp,
                breq.memory_type_bits,
                vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT,
            );
            let rb_mem = device
                .allocate_memory(&bai, None)
                .map_err(|e| format!("vkAllocateMemory (rb) failed ({e:?})"))?;
            device
                .bind_buffer_memory(rb, rb_mem, 0)
                .map_err(|e| format!("vkBindBufferMemory (rb) failed ({e:?})"))?;
            let rb_ptr = device
                .map_memory(rb_mem, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())
                .map_err(|e| format!("vkMapMemory (rb) failed ({e:?})"))?;

            // Pindahkan gambar keluaran ke GENERAL sekali (port akhir ahbCreate).
            let mut bi = vk::CommandBufferBeginInfo::default();
            bi.s_type = vk::StructureType::COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT;
            device
                .begin_command_buffer(cb, &bi)
                .map_err(|e| format!("vkBeginCommandBuffer (init) failed ({e:?})"))?;
            let barrier = Self::image_barrier(
                out,
                vk::ImageLayout::UNDEFINED,
                vk::ImageLayout::GENERAL,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::AccessFlags::empty(),
                vk::AccessFlags::SHADER_WRITE,
            );
            device.cmd_pipeline_barrier(
                cb,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[barrier],
            );
            device
                .end_command_buffer(cb)
                .map_err(|e| format!("vkEndCommandBuffer (init) failed ({e:?})"))?;
            let cbs = [cb];
            let mut si = vk::SubmitInfo::default();
            si.s_type = vk::StructureType::SUBMIT_INFO;
            si.command_buffer_count = 1;
            si.p_command_buffers = cbs.as_ptr();
            device
                .queue_submit(queue, &[si], fence)
                .map_err(|e| format!("vkQueueSubmit (init) failed ({e:?})"))?;
            device
                .wait_for_fences(&[fence], true, 5_000_000_000)
                .map_err(|e| format!("vkWaitForFences (init) failed ({e:?})"))?;
            device
                .reset_fences(&[fence])
                .map_err(|e| format!("vkResetFences (init) failed ({e:?})"))?;

            let props = instance.get_physical_device_properties(phys);

            Ok(Self {
                entry,
                instance,
                phys,
                props,
                device,
                queue,
                family,
                pool,
                cb,
                fence,
                sampler,
                layout,
                desc_pool,
                set,
                pipe_layout,
                pipe,
                out,
                out_mem,
                out_view,
                rb,
                rb_mem,
                rb_ptr,
                get_ahb_props,
                ahb_ext: true,
            })
        }
    }

    /// Image memory barrier (port barrierTo, vkbench.cpp:192).
    pub fn image_barrier(
        image: vk::Image,
        old: vk::ImageLayout,
        new: vk::ImageLayout,
        src_stage: vk::PipelineStageFlags,
        dst_stage: vk::PipelineStageFlags,
        src_access: vk::AccessFlags,
        dst_access: vk::AccessFlags,
    ) -> vk::ImageMemoryBarrier<'static> {
        let mut b = vk::ImageMemoryBarrier::default();
        b.s_type = vk::StructureType::IMAGE_MEMORY_BARRIER;
        b.src_access_mask = src_access;
        b.dst_access_mask = dst_access;
        b.old_layout = old;
        b.new_layout = new;
        b.src_queue_family_index = vk::QUEUE_FAMILY_IGNORED;
        b.dst_queue_family_index = vk::QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresource_range = vk::ImageSubresourceRange {
            aspect_mask: vk::ImageAspectFlags::COLOR,
            base_mip_level: 0,
            level_count: 1,
            base_array_layer: 0,
            layer_count: 1,
        };
        let _ = (src_stage, dst_stage);
        b
    }

    /// End -> submit -> wait -> reset. Pemanggil sudah begin + rekam.
    pub fn submit_wait(&self) -> Result<(), String> {
        unsafe {
            self.device
                .end_command_buffer(self.cb)
                .map_err(|e| format!("vkEndCommandBuffer failed ({e:?})"))?;
        }
        self.submit_only()
    }

    /// submit -> wait -> reset fence (command buffer sudah di-end pemanggil).
    pub fn submit_only(&self) -> Result<(), String> {
        unsafe {
            let cbs = [self.cb];
            let mut si = vk::SubmitInfo::default();
            si.s_type = vk::StructureType::SUBMIT_INFO;
            si.command_buffer_count = 1;
            si.p_command_buffers = cbs.as_ptr();
            self.device
                .queue_submit(self.queue, &[si], self.fence)
                .map_err(|e| format!("vkQueueSubmit failed ({e:?})"))?;
            self.device
                .wait_for_fences(&[self.fence], true, 5_000_000_000)
                .map_err(|e| format!("vkWaitForFences failed ({e:?})"))?;
            self.device
                .reset_fences(&[self.fence])
                .map_err(|e| format!("vkResetFences failed ({e:?})"))?;
            Ok(())
        }
    }
}

impl Drop for VkContext {
    fn drop(&mut self) {
        unsafe {
            let d = &self.device;
            let _ = d.device_wait_idle();
            if !self.rb_ptr.is_null() {
                let _ = d.unmap_memory(self.rb_mem);
            }
            let _ = d.destroy_buffer(self.rb, None);
            let _ = d.free_memory(self.rb_mem, None);
            let _ = d.destroy_image_view(self.out_view, None);
            let _ = d.destroy_image(self.out, None);
            let _ = d.free_memory(self.out_mem, None);
            let _ = d.destroy_sampler(self.sampler, None);
            let _ = d.destroy_pipeline(self.pipe, None);
            let _ = d.destroy_pipeline_layout(self.pipe_layout, None);
            let _ = d.destroy_descriptor_pool(self.desc_pool, None);
            let _ = d.destroy_descriptor_set_layout(self.layout, None);
            let _ = d.destroy_fence(self.fence, None);
            let _ = d.destroy_command_pool(self.pool, None);
            let _ = d.destroy_device(None);
            let _ = self.instance.destroy_instance(None);
        }
    }
}