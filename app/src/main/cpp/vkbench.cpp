// v43: v41 measured four chains and the cheap one (coarse 49 taps, refine 9 taps, warp) came in at
// 8.16 ms p95, so it fits 120 Hz. But the parts of one chain moved a lot between shapes: warp alone
// was 3.36 ms p50 in one chain and 4.00 ms in the next, with no code change between them. Six points
// out of sixty is not a stable p95. v43 measures with 200 frames, prints p99, and runs each chain
// twice so the spread shows. It also compares the frame format: the capture is 8-bit, so an 8-bit
// prev and cur halves the bytes the search and the warp read.
//
// v40: v39 proved the tiled search. With the tile in shared memory the search fell from 17.38 to
// 8.93 ms p95 (81 taps at half size) and the quarter-size pass from 180.51 to 5.89 ms, so v38's
// slowness was memory latency. The whole pyramid chain then cost 9.62 ms p95, against 8.33 ms at
// 120 Hz. That is close, but a real engine must also leave room for the game that runs next to it.
//
// v40 measures how far the taps can fall. v39 showed the coarse level only has to point the refine
// level at the right place, so it can compare one pixel per offset instead of a 3x3 block. Four
// chains: quality first (two levels, both with 3x3 blocks), one cheap level less, cheapest, and a
// single level at quarter size for comparison. Each chain reports every part alone and the whole
// chain in one submit.
//
// Report only. Nothing here captures, presents or changes the app.
#include <jni.h>
#include <android/hardware_buffer.h>
#include <android/hardware_buffer_jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/rect.h>
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "lsfg_shaders.h"

namespace {

constexpr const char* TAG = "FrameGenBench";

/** The push block of the shaders: vec2 size, vec2 vecSize, float t, int radius, int mode, int taps.
 *  Both shaders declare all eight members, so the range below equals the block of every shader. */
struct Push {
    float w, h;    // full frame size in pixels
    float vw, vh;  // size of the offset field in pixels
    float t;       // position between the two frames
    int32_t radius;
    int32_t mode;  // 0 = plain search, 1 = add the coarse offset
    int32_t taps;  // 1 = 3x3 block of differences, 0 = one pixel
};
static_assert(sizeof(Push) == 32, "push block must match the shaders");

/** One pass inside the command buffer. */
struct Pass {
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    int gw = 0, gh = 0;
    int radius = 0;
    int mode = 0;
    int taps = 1;
};

struct Objects {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkPhysicalDeviceProperties props{};
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    // One pool per set. v36 and v37 asked one pool for two sets and this driver said
    // VK_ERROR_OUT_OF_POOL_MEMORY; v38 proved one set per pool works. v39 added the third set.
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorPool descPool2 = VK_NULL_HANDLE;
    VkDescriptorPool descPool3 = VK_NULL_HANDLE;
    VkDescriptorSet searchSet = VK_NULL_HANDLE;
    VkDescriptorSet warpSet = VK_NULL_HANDLE;
    VkDescriptorSet coarseSet = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkImage prev = VK_NULL_HANDLE, cur = VK_NULL_HANDLE, out = VK_NULL_HANDLE;
    VkDeviceMemory prevMem = VK_NULL_HANDLE, curMem = VK_NULL_HANDLE, outMem = VK_NULL_HANDLE;
    VkImageView prevView = VK_NULL_HANDLE, curView = VK_NULL_HANDLE, outView = VK_NULL_HANDLE;
    // v43: the same two frames as 8-bit, the format a capture buffer has.
    VkImage prev8 = VK_NULL_HANDLE, cur8 = VK_NULL_HANDLE;
    VkDeviceMemory prev8Mem = VK_NULL_HANDLE, cur8Mem = VK_NULL_HANDLE;
    VkImageView prev8View = VK_NULL_HANDLE, cur8View = VK_NULL_HANDLE;
    VkImage dummy = VK_NULL_HANDLE;
    VkDeviceMemory dummyMem = VK_NULL_HANDLE;
    VkImageView dummyView = VK_NULL_HANDLE;
    // Offset fields: RG16F, lower resolution than the frame, one per search size.
    VkImage vecHalf = VK_NULL_HANDLE, vecQuarter = VK_NULL_HANDLE, vecEighth = VK_NULL_HANDLE;
    VkDeviceMemory vecHalfMem = VK_NULL_HANDLE, vecQuarterMem = VK_NULL_HANDLE,
                   vecEighthMem = VK_NULL_HANDLE;
    VkImageView vecHalfView = VK_NULL_HANDLE, vecQuarterView = VK_NULL_HANDLE,
                vecEighthView = VK_NULL_HANDLE;
    VkBuffer readback = VK_NULL_HANDLE;
    VkDeviceMemory readbackMem = VK_NULL_HANDLE;
    void* readbackPtr = nullptr;
    int width = 0, height = 0;
};

std::string g_error;

bool fail(const char* what, VkResult r) {
    char b[256];
    snprintf(b, sizeof b, "%s failed (VkResult %d)", what, (int) r);
    g_error = b;
    __android_log_print(ANDROID_LOG_ERROR, TAG, "%s", b);
    return false;
}

float halfToFloat(uint16_t h) {
    uint32_t s = (h >> 15) & 1u, e = (h >> 10) & 0x1fu, m = h & 0x3ffu, bits;
    if (e == 0) {
        if (m == 0) {
            bits = s << 31;
        } else {
            uint32_t ee = 127 - 15 + 1;
            while ((m & 0x400u) == 0) {
                m <<= 1;
                ee--;
            }
            m &= 0x3ffu;
            bits = (s << 31) | (ee << 23) | (m << 13);
        }
    } else if (e == 31) {
        bits = (s << 31) | 0x7f800000u | (m << 13);
    } else {
        bits = (s << 31) | ((e - 15 + 127) << 23) | (m << 13);
    }
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

uint32_t memoryType(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits,
                    VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return 0;
}

bool makeImage(Objects& o, int w, int h, VkFormat format, VkImageUsageFlags usage, VkImage* image,
               VkDeviceMemory* mem, VkImageView* view) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {(uint32_t) w, (uint32_t) h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = vkCreateImage(o.dev, &ci, nullptr, image);
    if (r != VK_SUCCESS) return fail("vkCreateImage", r);

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(o.dev, *image, &req);
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(o.pd, &mp);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memoryType(mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    r = vkAllocateMemory(o.dev, &ai, nullptr, mem);
    if (r != VK_SUCCESS) return fail("vkAllocateMemory(image)", r);
    r = vkBindImageMemory(o.dev, *image, *mem, 0);
    if (r != VK_SUCCESS) return fail("vkBindImageMemory", r);

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = *image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    r = vkCreateImageView(o.dev, &vi, nullptr, view);
    if (r != VK_SUCCESS) return fail("vkCreateImageView", r);
    return true;
}

void barrierTo(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to,
               VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
               VkAccessFlags srcAccess, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    vkCmdPipelineBarrier(cb, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

bool submitNow(Objects& o, const std::string& what) {
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &o.cb;
    VkResult r = vkQueueSubmit(o.queue, 1, &si, o.fence);
    if (r != VK_SUCCESS) return fail(("vkQueueSubmit " + what).c_str(), r);
    r = vkWaitForFences(o.dev, 1, &o.fence, VK_TRUE, 20000000000ull);
    if (r != VK_SUCCESS) return fail(("vkWaitForFences " + what).c_str(), r);
    vkResetFences(o.dev, 1, &o.fence);
    return true;
}

/** Clears prev to red, cur to green and the 1x1 stand-in to zero, then puts every image in the
 *  layout the descriptor sets name. */
bool prepareImages(Objects& o) {
    vkResetCommandBuffer(o.cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult r = vkBeginCommandBuffer(o.cb, &bi);
    if (r != VK_SUCCESS) return fail("vkBeginCommandBuffer", r);

    VkImage toClear[] = {o.prev, o.cur, o.dummy, o.prev8, o.cur8};
    for (VkImage i : toClear) {
        barrierTo(o.cb, i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                  VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    barrierTo(o.cb, o.out, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
              VK_ACCESS_SHADER_WRITE_BIT);
    VkImage vecs[] = {o.vecHalf, o.vecQuarter, o.vecEighth};
    for (VkImage i : vecs) {
        barrierTo(o.cb, i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }

    VkClearColorValue red{};
    red.float32[0] = 1.0f;
    red.float32[3] = 1.0f;
    VkClearColorValue green{};
    green.float32[1] = 1.0f;
    green.float32[3] = 1.0f;
    VkClearColorValue zero{};
    VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(o.cb, o.prev, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &red, 1, &all);
    vkCmdClearColorImage(o.cb, o.cur, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &green, 1, &all);
    vkCmdClearColorImage(o.cb, o.prev8, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &red, 1, &all);
    vkCmdClearColorImage(o.cb, o.cur8, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &green, 1, &all);
    vkCmdClearColorImage(o.cb, o.dummy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);

    for (VkImage i : toClear) {
        barrierTo(o.cb, i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_ACCESS_SHADER_READ_BIT);
    }
    // The offset fields start as read-only for the blend passes.
    for (VkImage i : vecs) {
        barrierTo(o.cb, i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }

    r = vkEndCommandBuffer(o.cb);
    if (r != VK_SUCCESS) return fail("vkEndCommandBuffer", r);
    return submitNow(o, "image prepare");
}

struct Stats {
    double p50 = 0, p95 = 0, p99 = 0, min = 0, mean = 0;
    int frames = 0;
};

Stats summarize(std::vector<double> v) {
    Stats s;
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (double d : v) sum += d;
    s.frames = (int) v.size();
    s.min = v.front();
    s.mean = sum / (double) v.size();
    s.p50 = v[v.size() / 2];
    s.p95 = v[(size_t) ((double) (v.size() - 1) * 0.95)];
    s.p99 = v[(size_t) ((double) (v.size() - 1) * 0.99)];
    return s;
}

/** One pass inside the command buffer: bind pipeline and set, push, dispatch. */
void recordPass(Objects& o, const Pass& p) {
    vkCmdBindPipeline(o.cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipe);
    vkCmdBindDescriptorSets(o.cb, VK_PIPELINE_BIND_POINT_COMPUTE, o.pipeLayout, 0, 1, &p.set, 0,
                            nullptr);
    Push push{(float) o.width, (float) o.height, (float) p.gw, (float) p.gh, 0.5f, p.radius,
              p.mode, p.taps};
    vkCmdPushConstants(o.cb, o.pipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    vkCmdDispatch(o.cb, (uint32_t) ((p.gw + 7) / 8), (uint32_t) ((p.gh + 7) / 8), 1);
}

/** Waits for the shader writes of one pass before the next pass reads them. */
void passBarrier(VkCommandBuffer cb) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
                       | VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         1, &mb, 0, nullptr, 0, nullptr);
}

/** Times one submit that holds every pass in the list, from submit to fence. */
bool timeSubmit(Objects& o, const std::vector<Pass>& passes, double* ms) {
    vkResetCommandBuffer(o.cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult r = vkBeginCommandBuffer(o.cb, &bi);
    if (r != VK_SUCCESS) return fail("vkBeginCommandBuffer", r);
    for (size_t i = 0; i < passes.size(); i++) {
        if (i > 0) passBarrier(o.cb);
        recordPass(o, passes[i]);
    }
    passBarrier(o.cb);
    r = vkEndCommandBuffer(o.cb);
    if (r != VK_SUCCESS) return fail("vkEndCommandBuffer", r);

    auto t0 = std::chrono::steady_clock::now();
    if (!submitNow(o, "dispatch")) return false;
    auto t1 = std::chrono::steady_clock::now();
    *ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return true;
}

/** Runs a shape many times and returns the times in milliseconds. */
bool collect(Objects& o, const std::string& label, const std::vector<Pass>& passes, int frames,
             Stats* out, std::string* err) {
    double warm = 0;
    for (int i = 0; i < 3; i++) {
        if (!timeSubmit(o, passes, &warm)) {
            *err = label + ": " + g_error;
            return false;
        }
    }
    std::vector<double> ms;
    ms.reserve(frames);
    for (int i = 0; i < frames; i++) {
        double d = 0;
        if (!timeSubmit(o, passes, &d)) {
            *err = label + ": " + g_error;
            return false;
        }
        ms.push_back(d);
    }
    *out = summarize(ms);
    return true;
}

/** Points one binding of one set at one image view. */
void rebind(Objects& o, VkDescriptorSet set, uint32_t binding, VkDescriptorType type,
            VkImageView view, VkImageLayout layout) {
    VkDescriptorImageInfo info{type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? o.sampler
                                                                               : VK_NULL_HANDLE,
                               view, layout};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = binding;
    w.descriptorCount = 1;
    w.descriptorType = type;
    w.pImageInfo = &info;
    vkUpdateDescriptorSets(o.dev, 1, &w, 0, nullptr);
}

/** Reads the centre pixel of the output back and compares it with the expected blend. */
bool readCentre(Objects& o, const char* label, float* rgb, bool* matches) {
    vkResetCommandBuffer(o.cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult r = vkBeginCommandBuffer(o.cb, &bi);
    if (r != VK_SUCCESS) return fail("vkBeginCommandBuffer", r);
    barrierTo(o.cb, o.out, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {o.width / 2, o.height / 2, 0};
    region.imageExtent = {1, 1, 1};
    vkCmdCopyImageToBuffer(o.cb, o.out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, o.readback, 1,
                           &region);
    r = vkEndCommandBuffer(o.cb);
    if (r != VK_SUCCESS) return fail("vkEndCommandBuffer", r);
    if (!submitNow(o, "readback")) return false;

    const uint16_t* half = (const uint16_t*) o.readbackPtr;
    rgb[0] = halfToFloat(half[0]);
    rgb[1] = halfToFloat(half[1]);
    rgb[2] = halfToFloat(half[2]);
    rgb[3] = halfToFloat(half[3]);
    // Red frame and green frame, mixed halfway: red 0.5, green 0.5, blue 0.
    *matches = std::fabs(rgb[0] - 0.5f) < 0.02f && std::fabs(rgb[1] - 0.5f) < 0.02f
               && std::fabs(rgb[2]) < 0.02f;
    __android_log_print(ANDROID_LOG_INFO, TAG, "%s centre pixel %.3f %.3f %.3f %.3f (%s)", label,
                        rgb[0], rgb[1], rgb[2], rgb[3], *matches ? "expected" : "unexpected");
    return true;
}

/** Allocates one descriptor set from a new pool, one set per pool.
 *  v36 and v37 asked for two sets from one pool, and this driver answered VK_ERROR_OUT_OF_POOL_MEMORY
 *  (-1000069000) even with four times the room. v35 asked for one set from one pool and worked. */
bool allocateOne(Objects& o, VkDescriptorPool* pool, VkDescriptorSet* set, const char* what) {
    VkResult last = VK_SUCCESS;
    for (int attempt = 0; attempt < 2; attempt++) {
        uint32_t m = attempt == 0 ? 1u : 4u;
        VkDescriptorPoolSize sizes[2] = {
                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16u * m},
                {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8u * m},
        };
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.maxSets = 1;
        dpci.poolSizeCount = 2;
        dpci.pPoolSizes = sizes;
        VkResult r = vkCreateDescriptorPool(o.dev, &dpci, nullptr, pool);
        if (r != VK_SUCCESS) {
            last = r;
            continue;
        }
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = *pool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &o.setLayout;
        r = vkAllocateDescriptorSets(o.dev, &dsai, set);
        if (r == VK_SUCCESS) {
            if (attempt > 0) {
                __android_log_print(ANDROID_LOG_INFO, TAG, "%s needed the larger pool", what);
            }
            return true;
        }
        last = r;
        vkDestroyDescriptorPool(o.dev, *pool, nullptr);
        *pool = VK_NULL_HANDLE;
    }
    return fail(what, last);
}

bool allocateSets(Objects& o) {
    if (!allocateOne(o, &o.descPool, &o.searchSet, "vkAllocateDescriptorSets (search set)")) {
        return false;
    }
    if (!allocateOne(o, &o.descPool2, &o.warpSet, "vkAllocateDescriptorSets (warp set)")) {
        return false;
    }
    return allocateOne(o, &o.descPool3, &o.coarseSet, "vkAllocateDescriptorSets (coarse set)");
}

bool setup(Objects& o) {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "FrameGenBench";
    app.applicationVersion = 40;
    app.pEngineName = "FrameGenProbe";
    app.engineVersion = 40;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkResult r = vkCreateInstance(&ici, nullptr, &o.instance);
    if (r != VK_SUCCESS) return fail("vkCreateInstance", r);

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(o.instance, &count, nullptr);
    if (count == 0) {
        g_error = "no Vulkan device";
        return false;
    }
    std::vector<VkPhysicalDevice> devs(count);
    vkEnumeratePhysicalDevices(o.instance, &count, devs.data());
    o.pd = devs[0];
    vkGetPhysicalDeviceProperties(o.pd, &o.props);

    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(o.pd, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(o.pd, &qn, qs.data());
    bool found = false;
    for (uint32_t i = 0; i < qn; i++) {
        if (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            o.family = i;
            found = true;
            break;
        }
    }
    if (!found) {
        g_error = "no compute queue family";
        return false;
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = o.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pNext = nullptr;
    r = vkCreateDevice(o.pd, &dci, nullptr, &o.dev);
    if (r != VK_SUCCESS) return fail("vkCreateDevice", r);
    vkGetDeviceQueue(o.dev, o.family, 0, &o.queue);

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = o.family;
    r = vkCreateCommandPool(o.dev, &pci, nullptr, &o.pool);
    if (r != VK_SUCCESS) return fail("vkCreateCommandPool", r);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = o.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    r = vkAllocateCommandBuffers(o.dev, &cai, &o.cb);
    if (r != VK_SUCCESS) return fail("vkAllocateCommandBuffers", r);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    r = vkCreateFence(o.dev, &fci, nullptr, &o.fence);
    if (r != VK_SUCCESS) return fail("vkCreateFence", r);

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    r = vkCreateSampler(o.dev, &sci, nullptr, &o.sampler);
    if (r != VK_SUCCESS) return fail("vkCreateSampler", r);

    // 0 prev, 1 cur, 3 the 1x1 stand-in, 4 the offset field: sampled images.
    // 2 the output: a storage image, RGBA16F for the blend and RG16F for the search.
    VkDescriptorSetLayoutBinding binds[5]{};
    for (int i = 0; i < 5; i++) {
        binds[i].binding = (uint32_t) i;
        binds[i].descriptorType = i == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                         : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo slci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    slci.bindingCount = 5;
    slci.pBindings = binds;
    r = vkCreateDescriptorSetLayout(o.dev, &slci, nullptr, &o.setLayout);
    if (r != VK_SUCCESS) return fail("vkCreateDescriptorSetLayout", r);

    if (!allocateSets(o)) return false;

    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &o.setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &range;
    r = vkCreatePipelineLayout(o.dev, &plci, nullptr, &o.pipeLayout);
    if (r != VK_SUCCESS) return fail("vkCreatePipelineLayout", r);

    const VkImageUsageFlags frame = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT
                                    | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                                    | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!makeImage(o, o.width, o.height, VK_FORMAT_R16G16B16A16_SFLOAT, frame, &o.prev, &o.prevMem,
                   &o.prevView)) return false;
    if (!makeImage(o, o.width, o.height, VK_FORMAT_R16G16B16A16_SFLOAT, frame, &o.cur, &o.curMem,
                   &o.curView)) return false;
    if (!makeImage(o, o.width, o.height, VK_FORMAT_R16G16B16A16_SFLOAT, frame, &o.out, &o.outMem,
                   &o.outView)) return false;
    if (!makeImage(o, o.width, o.height, VK_FORMAT_R8G8B8A8_UNORM, frame, &o.prev8, &o.prev8Mem,
                   &o.prev8View)) return false;
    if (!makeImage(o, o.width, o.height, VK_FORMAT_R8G8B8A8_UNORM, frame, &o.cur8, &o.cur8Mem,
                   &o.cur8View)) return false;
    if (!makeImage(o, 1, 1, VK_FORMAT_R16G16B16A16_SFLOAT,
                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &o.dummy,
                   &o.dummyMem, &o.dummyView)) return false;
    const VkImageUsageFlags vec = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT
                                  | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!makeImage(o, o.width / 2, o.height / 2, VK_FORMAT_R16G16_SFLOAT, vec, &o.vecHalf,
                   &o.vecHalfMem, &o.vecHalfView)) return false;
    if (!makeImage(o, o.width / 4, o.height / 4, VK_FORMAT_R16G16_SFLOAT, vec, &o.vecQuarter,
                   &o.vecQuarterMem, &o.vecQuarterView)) return false;
    if (!makeImage(o, o.width / 8, o.height / 8, VK_FORMAT_R16G16_SFLOAT, vec, &o.vecEighth,
                   &o.vecEighthMem, &o.vecEighthView)) return false;

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = 64;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    r = vkCreateBuffer(o.dev, &bci, nullptr, &o.readback);
    if (r != VK_SUCCESS) return fail("vkCreateBuffer", r);
    VkMemoryRequirements breq{};
    vkGetBufferMemoryRequirements(o.dev, o.readback, &breq);
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(o.pd, &mp);
    VkMemoryAllocateInfo bai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    bai.allocationSize = breq.size;
    bai.memoryTypeIndex = memoryType(mp, breq.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                     | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    r = vkAllocateMemory(o.dev, &bai, nullptr, &o.readbackMem);
    if (r != VK_SUCCESS) return fail("vkAllocateMemory(readback)", r);
    vkBindBufferMemory(o.dev, o.readback, o.readbackMem, 0);
    r = vkMapMemory(o.dev, o.readbackMem, 0, VK_WHOLE_SIZE, 0, &o.readbackPtr);
    if (r != VK_SUCCESS) return fail("vkMapMemory", r);

    // Search set: the storage image is the half-size offset field, binding 4 starts as the stand-in.
    VkDescriptorImageInfo sInfo[5] = {
            {o.sampler, o.prevView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {o.sampler, o.curView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {nullptr, o.vecHalfView, VK_IMAGE_LAYOUT_GENERAL},
            {o.sampler, o.dummyView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {o.sampler, o.dummyView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    };
    // Warp set: the storage image is the frame, binding 4 is the offset field.
    VkDescriptorImageInfo wInfo[5] = {
            {o.sampler, o.prevView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {o.sampler, o.curView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {nullptr, o.outView, VK_IMAGE_LAYOUT_GENERAL},
            {o.sampler, o.dummyView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {o.sampler, o.vecHalfView, VK_IMAGE_LAYOUT_GENERAL},
    };
    // Coarse set: the storage image is the 1/8 field, binding 4 starts as the stand-in.
    VkDescriptorImageInfo cInfo[5] = {
            {o.sampler, o.prevView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {o.sampler, o.curView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {nullptr, o.vecEighthView, VK_IMAGE_LAYOUT_GENERAL},
            {o.sampler, o.dummyView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {o.sampler, o.dummyView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    };
    VkWriteDescriptorSet w[15]{};
    VkDescriptorSet sets[3] = {o.searchSet, o.warpSet, o.coarseSet};
    VkDescriptorImageInfo* infos[3] = {sInfo, wInfo, cInfo};
    for (int s = 0; s < 3; s++) {
        for (int i = 0; i < 5; i++) {
            VkWriteDescriptorSet& d = w[s * 5 + i];
            d.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            d.dstSet = sets[s];
            d.dstBinding = (uint32_t) i;
            d.descriptorCount = 1;
            d.descriptorType = i == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                      : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            d.pImageInfo = &infos[s][i];
        }
    }
    vkUpdateDescriptorSets(o.dev, 15, w, 0, nullptr);
    return true;
}

bool makePipeline(Objects& o, const unsigned* spv, unsigned bytes, VkPipeline* out,
                  std::string* why) {
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = bytes;
    smci.pCode = spv;
    VkShaderModule module = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(o.dev, &smci, nullptr, &module);
    if (r != VK_SUCCESS) {
        *why = "vkCreateShaderModule " + std::to_string((int) r);
        return false;
    }
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = module;
    cpci.stage.pName = "main";
    cpci.layout = o.pipeLayout;
    r = vkCreateComputePipelines(o.dev, VK_NULL_HANDLE, 1, &cpci, nullptr, out);
    vkDestroyShaderModule(o.dev, module, nullptr);
    if (r != VK_SUCCESS) {
        *why = "vkCreateComputePipelines " + std::to_string((int) r);
        return false;
    }
    return true;
}

void teardown(Objects& o) {
    if (o.dev) {
        vkDeviceWaitIdle(o.dev);
        if (o.readbackPtr) vkUnmapMemory(o.dev, o.readbackMem);
        if (o.readback) vkDestroyBuffer(o.dev, o.readback, nullptr);
        if (o.readbackMem) vkFreeMemory(o.dev, o.readbackMem, nullptr);
        VkImageView views[] = {o.prevView, o.curView, o.outView, o.dummyView, o.vecHalfView,
                               o.vecQuarterView, o.vecEighthView, o.prev8View, o.cur8View};
        for (VkImageView v : views)
            if (v) vkDestroyImageView(o.dev, v, nullptr);
        VkImage images[] = {o.prev, o.cur, o.out, o.dummy, o.vecHalf, o.vecQuarter, o.vecEighth,
                            o.prev8, o.cur8};
        for (VkImage i : images)
            if (i) vkDestroyImage(o.dev, i, nullptr);
        VkDeviceMemory mems[] = {o.prevMem, o.curMem, o.outMem, o.dummyMem, o.vecHalfMem,
                                 o.vecQuarterMem, o.vecEighthMem, o.prev8Mem, o.cur8Mem};
        for (VkDeviceMemory m : mems)
            if (m) vkFreeMemory(o.dev, m, nullptr);
        if (o.sampler) vkDestroySampler(o.dev, o.sampler, nullptr);
        if (o.descPool) vkDestroyDescriptorPool(o.dev, o.descPool, nullptr);
        if (o.descPool2) vkDestroyDescriptorPool(o.dev, o.descPool2, nullptr);
        if (o.descPool3) vkDestroyDescriptorPool(o.dev, o.descPool3, nullptr);
        if (o.setLayout) vkDestroyDescriptorSetLayout(o.dev, o.setLayout, nullptr);
        if (o.pipeLayout) vkDestroyPipelineLayout(o.dev, o.pipeLayout, nullptr);
        if (o.fence) vkDestroyFence(o.dev, o.fence, nullptr);
        if (o.pool) vkDestroyCommandPool(o.dev, o.pool, nullptr);
        vkDestroyDevice(o.dev, nullptr);
    }
    if (o.instance) vkDestroyInstance(o.instance, nullptr);
}

std::string line(const char* fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    return std::string(b);
}

/** One engine chain: an optional coarse level, a refine level and the warp. */
struct Variant {
    const char* label;
    bool twoLevel;
    int coarseDiv, coarseRadius, coarseTaps;
    int fineDiv, fineRadius, fineTaps;
    bool frame8;  // v43: read the frames as 8-bit, the format a capture buffer has
};

std::string runBench(int width, int height, int frames) {
    Objects o;
    o.width = width;
    o.height = height;
    g_error.clear();
    std::string out = "Vulkan compute bench (v53)\n";

    if (!setup(o)) {
        out += "setup failed: " + g_error + "\n";
        teardown(o);
        return out;
    }
    out += line("device: %s, API %u.%u.%u, driver 0x%08x\n", o.props.deviceName,
                VK_API_VERSION_MAJOR(o.props.apiVersion), VK_API_VERSION_MINOR(o.props.apiVersion),
                VK_API_VERSION_PATCH(o.props.apiVersion), o.props.driverVersion);
    long pixels = (long) width * (long) height;
    double mb = (double) pixels * 8.0 / (1024.0 * 1024.0);
    out += line("limits: sets %u, samplers per stage %u, storage images per stage %u\n",
                o.props.limits.maxBoundDescriptorSets,
                o.props.limits.maxPerStageDescriptorSamplers,
                o.props.limits.maxPerStageDescriptorStorageImages);
    out += line("frame: %d x %d = %ld pixels; RGBA16F %.1f MB per image, RGBA8 half of that\n",
                width, height, pixels, mb);
    out += line("frames per shape: %d; time = submit to fence; each chain measured twice\n",
                frames);
    out += line("shared memory per workgroup: %d bytes (two float tiles of %d)\n", 2 * 26 * 26 * 4,
                26 * 26);
    out += "taps: 3x3 block = 9 differences per offset, one pixel = 1\n\n";

    VkPipeline warp = VK_NULL_HANDLE, tiled = VK_NULL_HANDLE;
    std::string why;
    if (!makePipeline(o, kWarpSpv, kWarpSpvSize, &warp, &why)) {
        out += "warp pipeline failed: " + why + "\n";
        teardown(o);
        return out;
    }
    if (!makePipeline(o, kTiledSpv, kTiledSpvSize, &tiled, &why)) {
        out += "tiled search pipeline failed: " + why + "\n";
        teardown(o);
        return out;
    }
    out += std::string("pipeline: search and warp FP32, one pass each\n\n");

    if (!prepareImages(o)) {
        out += "image prepare failed: " + g_error + "\n";
        teardown(o);
        return out;
    }

    std::string err;

    Variant vars[] = {
            {"cheap, RGBA16F frames: coarse 1/8 r3 (49 taps) + refine 1/4 r1 (9 taps) + warp", true,
             8, 3, 0, 4, 1, 0, false},
            {"cheap, RGBA8 frames: same chain, the capture format", true, 8, 3, 0, 4, 1, 0, true},
            {"one level, RGBA16F: 1/4 r1 (81 taps, +-4 px) + warp", false, 0, 0, 0, 4, 1, 1, false},
    };
    const int nVars = 3;
    double totals[nVars] = {0, 0, 0};
    out += "engine chains, each pass alone and the whole chain in one submit\n";
    for (int i = 0; i < nVars; i++) {
        Variant& v = vars[i];
        VkImageView fine = v.fineDiv == 2 ? o.vecHalfView : o.vecQuarterView;
        // The two frame inputs: 8-bit for the capture format, FP16 for the reference.
        VkImageView pv = v.frame8 ? o.prev8View : o.prevView;
        VkImageView cv = v.frame8 ? o.cur8View : o.curView;
        VkDescriptorSet sets[3] = {o.searchSet, o.warpSet, o.coarseSet};
        for (VkDescriptorSet s : sets) {
            rebind(o, s, 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, pv,
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            rebind(o, s, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, cv,
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        // The refine level writes the fine field; the coarse offset comes from binding 4.
        rebind(o, o.searchSet, 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, fine, VK_IMAGE_LAYOUT_GENERAL);
        rebind(o, o.searchSet, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
               v.twoLevel ? o.vecEighthView : o.dummyView,
               v.twoLevel ? VK_IMAGE_LAYOUT_GENERAL
                          : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        rebind(o, o.coarseSet, 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, o.vecEighthView,
               VK_IMAGE_LAYOUT_GENERAL);
        rebind(o, o.coarseSet, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, o.dummyView,
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        rebind(o, o.warpSet, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, fine,
               VK_IMAGE_LAYOUT_GENERAL);

        int fw = width / v.fineDiv, fh = height / v.fineDiv;
        int cw = v.twoLevel ? width / v.coarseDiv : 1;
        int ch = v.twoLevel ? height / v.coarseDiv : 1;
        Pass coarsePass{tiled, o.coarseSet, cw, ch, v.coarseRadius, 0, v.coarseTaps};
        Pass refinePass{tiled, o.searchSet, fw, fh, v.fineRadius, v.twoLevel ? 1 : 0, v.fineTaps};
        Pass warpPass{warp, o.warpSet, width, height, v.fineRadius, 0, 1};
        std::vector<Pass> chain;
        if (v.twoLevel) chain.push_back(coarsePass);
        chain.push_back(refinePass);
        chain.push_back(warpPass);

        out += line("  %s\n", v.label);
        if (v.twoLevel) {
            Stats s{};
            if (!collect(o, "coarse", {coarsePass}, frames, &s, &err)) {
                out += "    coarse failed: " + err + "\n";
                teardown(o);
                return out;
            }
            out += line("    coarse alone: p50 %.2f, p95 %.2f, p99 %.2f ms\n", s.p50, s.p95,
                        s.p99);
        }
        Stats r{};
        if (!collect(o, "refine", {refinePass}, frames, &r, &err)) {
            out += "    refine failed: " + err + "\n";
            teardown(o);
            return out;
        }
        out += line("    refine alone: p50 %.2f, p95 %.2f, p99 %.2f ms\n", r.p50, r.p95, r.p99);
        Stats w{};
        if (!collect(o, "warp", {warpPass}, frames, &w, &err)) {
            out += "    warp failed: " + err + "\n";
            teardown(o);
            return out;
        }
        out += line("    warp alone: p50 %.2f, p95 %.2f, p99 %.2f ms\n", w.p50, w.p95, w.p99);
        Stats all{};
        if (!collect(o, "chain", chain, frames, &all, &err)) {
            out += "    chain failed: " + err + "\n";
            teardown(o);
            return out;
        }
        Stats again{};
        if (!collect(o, "chain 2", chain, frames, &again, &err)) {
            out += "    chain failed: " + err + "\n";
            teardown(o);
            return out;
        }
        totals[i] = (all.p95 + again.p95) / 2.0;
        out += line("    chain in one submit: p50 %.2f, p95 %.2f, p99 %.2f ms\n", all.p50, all.p95,
                    all.p99);
        out += line("    chain again:         p50 %.2f, p95 %.2f, p99 %.2f ms\n\n", again.p50,
                    again.p95, again.p99);
    }

    float rgb[4] = {0, 0, 0, 0};
    bool matches = false;
    if (readCentre(o, "output", rgb, &matches)) {
        out += line("output check (centre pixel): %.3f %.3f %.3f, expected 0.500 0.500 0.000 -> %s\n",
                    rgb[0], rgb[1], rgb[2], matches ? "PASS" : "FAIL");
    } else {
        out += "output check failed: " + g_error + "\n";
    }
    out += "null descriptor: binding 3 holds a 1x1 image, the stand-in for VK_NULL_HANDLE here\n";
        out += "v41 for comparison, same device: cheap chain 8.16 ms p95, 60 frames per shape\n\n";

    out += "budget: 8.33 ms per frame at 120 Hz, 16.67 ms at 60 Hz\n";
    out += "  the game needs its part too: 4 ms of frame generation leaves 4.33 ms at 120 Hz\n";
    for (int i = 0; i < nVars; i++) {
        const char* fit = totals[i] <= 4.0 ? "fits 120 Hz with room for the game"
                          : totals[i] <= 8.33 ? "fits 120 Hz alone"
                                              : totals[i] <= 16.67 ? "fits 60 Hz only"
                                                                  : "too slow for both";
        out += line("  chain %d mean p95 %.2f ms -> %s\n", i + 1, totals[i], fit);
    }

    if (warp) vkDestroyPipeline(o.dev, warp, nullptr);
    if (tiled) vkDestroyPipeline(o.dev, tiled, nullptr);
    teardown(o);
    return out;
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_dev_framegen_probe_GpuBridge_nativeComputeBench(JNIEnv* env, jclass, jint width, jint height,
                                                     jint frames) {
    int w = width > 0 ? width : 720;
    int h = height > 0 ? height : 1600;
    int n = frames > 0 ? frames : 60;
    std::string text = runBench(w, h, n);
    return env->NewStringUTF(text.c_str());
}

// ------------------------------------------------------------------ capture buffer import
// v41: the engine must read the frames that SurfaceFlinger hands out, without a copy. Android has
// one path for that: import the AHardwareBuffer as a VkImage through
// VK_ANDROID_external_memory_android_hardware_buffer. This part does that, then reads the centre
// pixel on the GPU and on the CPU, so a pass means the GPU really saw the capture.

namespace {

struct Ahb {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkPhysicalDeviceProperties props{};
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkImage out = VK_NULL_HANDLE;
    VkDeviceMemory outMem = VK_NULL_HANDLE;
    VkImageView outView = VK_NULL_HANDLE;
    VkBuffer rb = VK_NULL_HANDLE;
    VkDeviceMemory rbMem = VK_NULL_HANDLE;
    void* rbPtr = nullptr;
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID getAhbProps = nullptr;
    bool extEnabled = false;
};

void ahbTeardown(Ahb& a) {
    if (a.dev) {
        vkDeviceWaitIdle(a.dev);
        if (a.rbPtr) vkUnmapMemory(a.dev, a.rbMem);
        if (a.rb) vkDestroyBuffer(a.dev, a.rb, nullptr);
        if (a.rbMem) vkFreeMemory(a.dev, a.rbMem, nullptr);
        if (a.outView) vkDestroyImageView(a.dev, a.outView, nullptr);
        if (a.out) vkDestroyImage(a.dev, a.out, nullptr);
        if (a.outMem) vkFreeMemory(a.dev, a.outMem, nullptr);
        if (a.sampler) vkDestroySampler(a.dev, a.sampler, nullptr);
        if (a.pipe) vkDestroyPipeline(a.dev, a.pipe, nullptr);
        if (a.pipeLayout) vkDestroyPipelineLayout(a.dev, a.pipeLayout, nullptr);
        if (a.descPool) vkDestroyDescriptorPool(a.dev, a.descPool, nullptr);
        if (a.layout) vkDestroyDescriptorSetLayout(a.dev, a.layout, nullptr);
        if (a.fence) vkDestroyFence(a.dev, a.fence, nullptr);
        if (a.pool) vkDestroyCommandPool(a.dev, a.pool, nullptr);
        vkDestroyDevice(a.dev, nullptr);
    }
    if (a.instance) vkDestroyInstance(a.instance, nullptr);
}

const char* vkFormatName(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
        case VK_FORMAT_R8G8B8A8_SRGB: return "R8G8B8A8_SRGB";
        case VK_FORMAT_R5G6B5_UNORM_PACK16: return "R5G6B5_UNORM_PACK16";
        case VK_FORMAT_R16G16B16A16_SFLOAT: return "R16G16B16A16_SFLOAT";
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "A2B10G10R10_UNORM_PACK32";
        case VK_FORMAT_UNDEFINED: return "UNDEFINED (external format)";
        default: return "other";
    }
}

/** Creates the device, the 1x1 sample pipeline and the readback. */
bool ahbCreate(Ahb& a) {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "FrameGenAhb";
    app.applicationVersion = 41;
    app.pEngineName = "FrameGenProbe";
    app.engineVersion = 41;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkResult r = vkCreateInstance(&ici, nullptr, &a.instance);
    if (r != VK_SUCCESS) return fail("vkCreateInstance (ahb)", r);

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(a.instance, &count, nullptr);
    if (count == 0) {
        g_error = "no Vulkan device";
        return false;
    }
    std::vector<VkPhysicalDevice> devs(count);
    vkEnumeratePhysicalDevices(a.instance, &count, devs.data());
    a.pd = devs[0];
    vkGetPhysicalDeviceProperties(a.pd, &a.props);

    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(a.pd, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(a.pd, &qn, qs.data());
    bool found = false;
    for (uint32_t i = 0; i < qn; i++) {
        if (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            a.family = i;
            found = true;
            break;
        }
    }
    if (!found) {
        g_error = "no compute queue family";
        return false;
    }

    // The device extension that carries the AHardwareBuffer import.
    uint32_t en = 0;
    vkEnumerateDeviceExtensionProperties(a.pd, nullptr, &en, nullptr);
    std::vector<VkExtensionProperties> exts(en);
    vkEnumerateDeviceExtensionProperties(a.pd, nullptr, &en, exts.data());
    for (const VkExtensionProperties& e : exts) {
        if (strcmp(e.extensionName,
                   VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME) == 0) {
            a.extEnabled = true;
        }
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = a.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    const char* names[1] = {VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = a.extEnabled ? 1u : 0u;
    dci.ppEnabledExtensionNames = a.extEnabled ? names : nullptr;
    r = vkCreateDevice(a.pd, &dci, nullptr, &a.dev);
    if (r != VK_SUCCESS) return fail("vkCreateDevice (ahb)", r);
    vkGetDeviceQueue(a.dev, a.family, 0, &a.queue);
    if (a.extEnabled) {
        a.getAhbProps = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID) vkGetDeviceProcAddr(
                a.dev, "vkGetAndroidHardwareBufferPropertiesANDROID");
        if (!a.getAhbProps) a.extEnabled = false;
    }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = a.family;
    r = vkCreateCommandPool(a.dev, &pci, nullptr, &a.pool);
    if (r != VK_SUCCESS) return fail("vkCreateCommandPool (ahb)", r);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = a.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    r = vkAllocateCommandBuffers(a.dev, &cai, &a.cb);
    if (r != VK_SUCCESS) return fail("vkAllocateCommandBuffers (ahb)", r);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    r = vkCreateFence(a.dev, &fci, nullptr, &a.fence);
    if (r != VK_SUCCESS) return fail("vkCreateFence (ahb)", r);

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    r = vkCreateSampler(a.dev, &sci, nullptr, &a.sampler);
    if (r != VK_SUCCESS) return fail("vkCreateSampler (ahb)", r);

    VkDescriptorSetLayoutBinding binds[2]{};
    binds[0].binding = 0;
    binds[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binds[0].descriptorCount = 1;
    binds[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    binds[1] = binds[0];
    binds[1].binding = 2;
    binds[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    VkDescriptorSetLayoutCreateInfo slci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    slci.bindingCount = 2;
    slci.pBindings = binds;
    r = vkCreateDescriptorSetLayout(a.dev, &slci, nullptr, &a.layout);
    if (r != VK_SUCCESS) return fail("vkCreateDescriptorSetLayout (ahb)", r);

    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4},
                                     {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = sizes;
    r = vkCreateDescriptorPool(a.dev, &dpci, nullptr, &a.descPool);
    if (r != VK_SUCCESS) return fail("vkCreateDescriptorPool (ahb)", r);
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = a.descPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &a.layout;
    r = vkAllocateDescriptorSets(a.dev, &dsai, &a.set);
    if (r != VK_SUCCESS) return fail("vkAllocateDescriptorSets (ahb)", r);

    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &a.layout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &range;
    r = vkCreatePipelineLayout(a.dev, &plci, nullptr, &a.pipeLayout);
    if (r != VK_SUCCESS) return fail("vkCreatePipelineLayout (ahb)", r);

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = kAhbSpvSize;
    smci.pCode = kAhbSpv;
    VkShaderModule module = VK_NULL_HANDLE;
    r = vkCreateShaderModule(a.dev, &smci, nullptr, &module);
    if (r != VK_SUCCESS) return fail("vkCreateShaderModule (ahb)", r);
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = module;
    cpci.stage.pName = "main";
    cpci.layout = a.pipeLayout;
    r = vkCreateComputePipelines(a.dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &a.pipe);
    vkDestroyShaderModule(a.dev, module, nullptr);
    if (r != VK_SUCCESS) return fail("vkCreateComputePipelines (ahb)", r);

    // The 1x1 RGBA16F image that receives the CPU-checked pixel.
    VkImageCreateInfo ici2{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici2.imageType = VK_IMAGE_TYPE_2D;
    ici2.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ici2.extent = {4, 1, 1};
    ici2.mipLevels = 1;
    ici2.arrayLayers = 1;
    ici2.samples = VK_SAMPLE_COUNT_1_BIT;
    ici2.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici2.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici2.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    r = vkCreateImage(a.dev, &ici2, nullptr, &a.out);
    if (r != VK_SUCCESS) return fail("vkCreateImage (ahb out)", r);
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(a.dev, a.out, &req);
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(a.pd, &mp);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memoryType(mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    r = vkAllocateMemory(a.dev, &ai, nullptr, &a.outMem);
    if (r != VK_SUCCESS) return fail("vkAllocateMemory (ahb out)", r);
    vkBindImageMemory(a.dev, a.out, a.outMem, 0);
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = a.out;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    r = vkCreateImageView(a.dev, &vci, nullptr, &a.outView);
    if (r != VK_SUCCESS) return fail("vkCreateImageView (ahb out)", r);

    VkDescriptorImageInfo info{nullptr, a.outView, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = a.set;
    w.dstBinding = 2;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w.pImageInfo = &info;
    vkUpdateDescriptorSets(a.dev, 1, &w, 0, nullptr);

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = 64;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    r = vkCreateBuffer(a.dev, &bci, nullptr, &a.rb);
    if (r != VK_SUCCESS) return fail("vkCreateBuffer (ahb)", r);
    VkMemoryRequirements breq{};
    vkGetBufferMemoryRequirements(a.dev, a.rb, &breq);
    VkMemoryAllocateInfo bai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    bai.allocationSize = breq.size;
    bai.memoryTypeIndex = memoryType(mp, breq.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                     | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    r = vkAllocateMemory(a.dev, &bai, nullptr, &a.rbMem);
    if (r != VK_SUCCESS) return fail("vkAllocateMemory (ahb readback)", r);
    vkBindBufferMemory(a.dev, a.rb, a.rbMem, 0);
    r = vkMapMemory(a.dev, a.rbMem, 0, VK_WHOLE_SIZE, 0, &a.rbPtr);
    if (r != VK_SUCCESS) return fail("vkMapMemory (ahb readback)", r);

    // Put the 1x1 output image in GENERAL once.
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    r = vkBeginCommandBuffer(a.cb, &bi);
    if (r != VK_SUCCESS) return fail("vkBeginCommandBuffer (ahb)", r);
    barrierTo(a.cb, a.out, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
              VK_ACCESS_SHADER_WRITE_BIT);
    r = vkEndCommandBuffer(a.cb);
    if (r != VK_SUCCESS) return fail("vkEndCommandBuffer (ahb)", r);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &a.cb;
    r = vkQueueSubmit(a.queue, 1, &si, a.fence);
    if (r != VK_SUCCESS) return fail("vkQueueSubmit (ahb)", r);
    r = vkWaitForFences(a.dev, 1, &a.fence, VK_TRUE, 5000000000ull);
    if (r != VK_SUCCESS) return fail("vkWaitForFences (ahb)", r);
    vkResetFences(a.dev, 1, &a.fence);
    return true;
}

/** Pixel the sample shader reads for point i: the four quadrant centres. */
void ahbPoint(int i, const AHardwareBuffer_Desc& d, int* x, int* y) {
    *x = (int) (float(d.width) * (float(i & 1) * 0.5f + 0.25f));
    *y = (int) (float(d.height) * (float(i >> 1) * 0.5f + 0.25f));
}

/** Reads the same four points on the CPU, for the comparison. v50: lock the whole buffer and read
 *  with the stride the descriptor reports, which is the only layout the CPU side can trust. Then lock
 *  each point as a 1x1 rect and read ptr[0], to see whether the rect is honoured. The two results
 *  land in rgb[0..15] (stride read) and rgb[16..31] (rect read). out[13] = stride, out[14] = 1 when
 *  the four rect locks give different pointers (honoured), 2 when they give the same pointer. */
void ahbCpuPoints(AHardwareBuffer* buf, const AHardwareBuffer_Desc& d, float* rgb, int* out) {
    for (int i = 0; i < 32; i++) rgb[i] = -1.0f;
    int stride = (int) d.stride;
    if (stride <= 0) stride = (int) d.width;
    out[13] = stride;
    out[14] = 0;

    // Whole-buffer lock, read with stride.
    void* base = nullptr;
    int wholeRc = AHardwareBuffer_lock(buf, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &base);
    if (wholeRc == 0 && base) {
        for (int i = 0; i < 4; i++) {
            int x = 0, y = 0;
            ahbPoint(i, d, &x, &y);
            int off = y * stride + x;
            const uint8_t* b = (const uint8_t*) base;
            if (d.format == AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM) {
                for (int c = 0; c < 3; c++) rgb[i * 4 + c] = b[off * 4 + c] / 255.0f;
            } else if (d.format == AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT) {
                const uint16_t* h = (const uint16_t*) base;
                for (int c = 0; c < 3; c++) rgb[i * 4 + c] = halfToFloat(h[off * 4 + c]);
            }
        }
        AHardwareBuffer_unlock(buf, nullptr);
    }

    // 1x1 rect locks, read ptr[0] of each.
    void* firstPtr = nullptr;
    int any = 0;
    for (int i = 0; i < 4; i++) {
        int x = 0, y = 0;
        ahbPoint(i, d, &x, &y);
        ARect rect{(int32_t) x, (int32_t) y, (int32_t) (x + 1), (int32_t) (y + 1)};
        void* ptr = nullptr;
        int rc = AHardwareBuffer_lock(buf, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, &rect, &ptr);
        if (rc != 0 || !ptr) {
            AHardwareBuffer_unlock(buf, nullptr);
            continue;
        }
        if (i == 0) firstPtr = ptr;
        if (any && i == 3) {
            out[14] = (ptr == firstPtr) ? 2 : 1;
        }
        any = 1;
        const uint8_t* b = (const uint8_t*) ptr;
        if (d.format == AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM) {
            for (int c = 0; c < 3; c++) rgb[16 + i * 4 + c] = b[c] / 255.0f;
        } else if (d.format == AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT) {
            const uint16_t* h = (const uint16_t*) ptr;
            for (int c = 0; c < 3; c++) rgb[16 + i * 4 + c] = halfToFloat(h[c]);
        }
        AHardwareBuffer_unlock(buf, nullptr);
    }
}

/** Runs the 4x1 sample pass over the imported image and reads the result back into px[16].
 *  first: true moves the image out of UNDEFINED; later calls sample it again in place. */
bool ahbSample(Ahb& a, VkImageView view, const AHardwareBuffer_Desc& d, float* px, int* us,
               bool first) {
    VkDescriptorImageInfo src{a.sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = a.set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &src;
    vkUpdateDescriptorSets(a.dev, 1, &w, 0, nullptr);

    const int64_t t0 = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now().time_since_epoch()).count();
    vkResetCommandBuffer(a.cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult r = vkBeginCommandBuffer(a.cb, &bi);
    if (r != VK_SUCCESS) {
        fail("vkBeginCommandBuffer (sample)", r);
        return false;
    }
    if (first) {
        barrierTo(a.cb, a.out, VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_READ_BIT);
    }
    vkCmdBindPipeline(a.cb, VK_PIPELINE_BIND_POINT_COMPUTE, a.pipe);
    vkCmdBindDescriptorSets(a.cb, VK_PIPELINE_BIND_POINT_COMPUTE, a.pipeLayout, 0, 1, &a.set, 0,
                            nullptr);
    Push push{(float) d.width, (float) d.height, 0.0f, 0.0f, 0.5f, 0, 0, 0};
    vkCmdPushConstants(a.cb, a.pipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    vkCmdDispatch(a.cb, 1, 1, 1);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(a.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {4, 1, 1};
    vkCmdCopyImageToBuffer(a.cb, a.out, VK_IMAGE_LAYOUT_GENERAL, a.rb, 1, &region);
    r = vkEndCommandBuffer(a.cb);
    if (r != VK_SUCCESS) {
        fail("vkEndCommandBuffer (sample)", r);
        return false;
    }
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &a.cb;
    r = vkQueueSubmit(a.queue, 1, &si, a.fence);
    if (r == VK_SUCCESS) r = vkWaitForFences(a.dev, 1, &a.fence, VK_TRUE, 5000000000ull);
    vkResetFences(a.dev, 1, &a.fence);
    const int64_t t1 = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now().time_since_epoch()).count();
    *us = (int) (t1 - t0);
    if (r != VK_SUCCESS) {
        fail("sample submit of the capture buffer", r);
        return false;
    }
    const uint16_t* h = (const uint16_t*) a.rbPtr;
    for (int i = 0; i < 16; i++) px[i] = halfToFloat(h[i]);
    return true;
}

/** Imports one capture buffer, samples its centre pixel, and fills out[] and rgb[].
 *  out[0] import us, out[1] first sample us, out[2] CPU lock wait us, out[3] second sample us,
 *  out[4] first sample ok, out[5] second sample ok, out[6] reserved, out[7] AHB format,
 *  out[8] CPU lock result, out[9..10] width and height, out[11] layers, out[12] VkFormat.
 *  rgb[0..3] GPU centre pixel, rgb[4..7] CPU centre pixel. Returns 0 on ok. */
int ahbImport(Ahb& a, AHardwareBuffer* buf, int* out, float* rgb) {
    AHardwareBuffer_Desc d{};
    AHardwareBuffer_describe(buf, &d);
    out[7] = (int) d.format;
    out[9] = (int) d.width;
    out[10] = (int) d.height;
    out[11] = (int) d.layers;
    if (!a.extEnabled) {
        g_error = "device extension VK_ANDROID_external_memory_android_hardware_buffer is missing";
        return -1;
    }

    VkAndroidHardwareBufferFormatPropertiesANDROID fp{
            VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
    VkAndroidHardwareBufferPropertiesANDROID p{
            VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    p.pNext = &fp;
    VkResult r = a.getAhbProps(a.dev, buf, &p);
    if (r != VK_SUCCESS) {
        fail("vkGetAndroidHardwareBufferPropertiesANDROID", r);
        return (int) r;
    }
    out[12] = (int) fp.format;
    if (fp.format == VK_FORMAT_UNDEFINED) {
        g_error = "the buffer has an external format (" + std::to_string(fp.externalFormat)
                  + "); it needs a VkExternalFormatANDROID and a YCbCr conversion";
        return -2;
    }

    const int64_t t0 = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now().time_since_epoch()).count();
    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.pNext = &ext;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fp.format;
    ci.extent = {d.width, d.height, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = d.layers > 0 ? d.layers : 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    r = vkCreateImage(a.dev, &ci, nullptr, &image);
    if (r != VK_SUCCESS) {
        fail("vkCreateImage (capture buffer)", r);
        return (int) r;
    }

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(a.dev, image, &req);
    VkImportAndroidHardwareBufferInfoANDROID import{
            VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
    import.buffer = buf;
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.image = image;
    ded.pNext = &import;
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(a.pd, &mp);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &ded;
    ai.allocationSize = p.allocationSize;
    ai.memoryTypeIndex = memoryType(mp, req.memoryTypeBits & p.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    r = vkAllocateMemory(a.dev, &ai, nullptr, &mem);
    if (r != VK_SUCCESS) {
        vkDestroyImage(a.dev, image, nullptr);
        fail("vkAllocateMemory (capture buffer)", r);
        return (int) r;
    }
    r = vkBindImageMemory(a.dev, image, mem, 0);
    if (r != VK_SUCCESS) {
        vkFreeMemory(a.dev, mem, nullptr);
        vkDestroyImage(a.dev, image, nullptr);
        fail("vkBindImageMemory (capture buffer)", r);
        return (int) r;
    }
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fp.format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    r = vkCreateImageView(a.dev, &vci, nullptr, &view);
    if (r != VK_SUCCESS) {
        vkFreeMemory(a.dev, mem, nullptr);
        vkDestroyImage(a.dev, image, nullptr);
        fail("vkCreateImageView (capture buffer)", r);
        return (int) r;
    }
    const int64_t t1 = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now().time_since_epoch()).count();
    out[0] = (int) (t1 - t0);

    // Sample 1: the buffer as it arrives, before any CPU lock. v41 read here and saw black while
    // the CPU saw grey, so this number tells whether the GPU read content that was not written yet.
    bool ok1 = ahbSample(a, view, d, rgb, &out[1], true);
    out[4] = ok1 ? 1 : 0;

    // The CPU lock waits for the producer of the buffer. Lock and unlock the whole buffer once.
    const int64_t l0 = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now().time_since_epoch()).count();
    void* syncPtr = nullptr;
    int lockRc = AHardwareBuffer_lock(buf, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr,
                                      &syncPtr);
    if (lockRc == 0) AHardwareBuffer_unlock(buf, nullptr);
    const int64_t l1 = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now().time_since_epoch()).count();
    out[2] = (int) (l1 - l0);
    out[8] = lockRc;

    // Sample 2: the same buffer after that wait. A match with the CPU here means the content was
    // late, not wrong.
    bool ok2 = ahbSample(a, view, d, rgb + 16, &out[3], false);
    out[5] = ok2 ? 1 : 0;
    ahbCpuPoints(buf, d, rgb + 32, out);
    out[6] = 1;

    vkDestroyImageView(a.dev, view, nullptr);
    vkFreeMemory(a.dev, mem, nullptr);
    vkDestroyImage(a.dev, image, nullptr);
    return (ok1 && ok2) ? 0 : -3;
}

}  // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_dev_framegen_probe_GpuBridge_nativeAhbInit(JNIEnv*, jclass) {
    Ahb* a = new Ahb();
    g_error.clear();
    if (!ahbCreate(*a)) {
        ahbTeardown(*a);
        delete a;
        return 0;
    }
    return (jlong) (intptr_t) a;
}

extern "C" JNIEXPORT jstring JNICALL
Java_dev_framegen_probe_GpuBridge_nativeAhbReport(JNIEnv* env, jclass, jlong handle) {
    Ahb* a = (Ahb*) (intptr_t) handle;
    if (!a) return env->NewStringUTF("no context");
    std::string t = line("vulkan device: %s, driver 0x%08x\n", a->props.deviceName,
                         a->props.driverVersion);
    t += std::string("AHB import extension: ")
         + (a->extEnabled ? "yes" : "no") + "\n";
    if (a->extEnabled) {
        t += std::string("entry point vkGetAndroidHardwareBufferPropertiesANDROID: ")
             + (a->getAhbProps ? "yes" : "no") + "\n";
    }
    return env->NewStringUTF(t.c_str());
}

extern "C" JNIEXPORT jint JNICALL
Java_dev_framegen_probe_GpuBridge_nativeAhbImport(JNIEnv* env, jclass, jlong handle,
                                                  jobject hbObject, jintArray outArray,
                                                  jfloatArray rgbArray) {
    Ahb* a = (Ahb*) (intptr_t) handle;
    if (!a) return -1;
    AHardwareBuffer* buf = AHardwareBuffer_fromHardwareBuffer(env, hbObject);
    if (!buf) {
        g_error = "AHardwareBuffer_fromHardwareBuffer returned null";
        return -1;
    }
    int out[16] = {0};
    float rgb[64] = {0};
    int rc = ahbImport(*a, buf, out, rgb);
    env->SetIntArrayRegion(outArray, 0, 16, out);
    env->SetFloatArrayRegion(rgbArray, 0, 64, rgb);
    if (rc != 0) {
        __android_log_print(ANDROID_LOG_ERROR, TAG, "ahb import: %s", g_error.c_str());
    }
    return rc;
}

extern "C" JNIEXPORT jstring JNICALL
Java_dev_framegen_probe_GpuBridge_nativeAhbLastError(JNIEnv* env, jclass) {
    return env->NewStringUTF(g_error.c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_dev_framegen_probe_GpuBridge_nativeAhbRelease(JNIEnv*, jclass, jlong handle) {
    Ahb* a = (Ahb*) (intptr_t) handle;
    if (!a) return;
    ahbTeardown(*a);
    delete a;
}

// ------------------------------------------------------------------ quality test (v46)
// Three real capture frames A, B, C in a row. The chain builds the middle frame from A and C at
// t = 0.5, and the CPU compares it with B, the frame that really sat between them. A plain
// cross-fade of A and C is the reference: a chain that does not beat the cross-fade adds nothing.
// Cost is measured at the real sizes: capture 360x800 in, frame 720x1600 out.

namespace {

/** The best match of the middle frame against the real one, in 0..1 per channel. */
struct Score {
    double motion;   // mean |C - A|, so a still scene is visible in the report
    double middle;   // mean |B - A|, used to find where B sits between A and C
    double t;        // middle position, mean |B - A| / mean |C - A|
    double mae[5];   // mean |generated - B| per plan
    double p50[5];
    double p95[5];
    double gpuP50[5];
    double gpuP95[5];
    int frames;
};

const char* kPlanLabel[4] = {
        "cross-fade only (no search)",
        "cheap: coarse 1/8 r3 one pixel + refine 1/4 r1 one pixel",
        "one level: 1/4 size r1, 3x3 block",
        "pyramid: coarse 1/8 r3 3x3 + refine 1/4 r1 3x3",
};

struct Plan {
    bool twoLevel;
    int coarseRadius, coarseTaps;
    int fineRadius, fineTaps;
    bool fade;  // warp with a zero offset field
};

const Plan kPlans[5] = {
        {false, 0, 0, 0, 0, true},
        {true, 3, 0, 1, 0, false},
        {true, 3, 0, 1, 1, false},  // coarse 1 px + refine block: new in v49
        {false, 0, 0, 1, 1, false},  // v53: reduced from r2 (225 taps) to r1 (81 taps)
        {true, 3, 1, 1, 1, false},
};

struct Qual {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkPhysicalDeviceProperties props{};
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool pools[4] = {};
    VkDescriptorSet sets[4] = {};  // 0 search, 1 warp, 2 coarse, 3 diff
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkPipeline warp = VK_NULL_HANDLE, tiled = VK_NULL_HANDLE, diff = VK_NULL_HANDLE;
    VkImage out = VK_NULL_HANDLE, dummy = VK_NULL_HANDLE;
    VkDeviceMemory outMem = VK_NULL_HANDLE, dummyMem = VK_NULL_HANDLE;
    VkImageView outView = VK_NULL_HANDLE, outSampled = VK_NULL_HANDLE, dummyView = VK_NULL_HANDLE;
    VkImage field[3] = {};  // 0 half, 1 quarter, 2 eighth of the frame
    VkDeviceMemory fieldMem[3] = {};
    VkImageView fieldView[3] = {};
    VkImage diffImg = VK_NULL_HANDLE;
    VkDeviceMemory diffMem = VK_NULL_HANDLE;
    VkImageView diffView = VK_NULL_HANDLE;
    VkBuffer rb = VK_NULL_HANDLE;
    VkDeviceMemory rbMem = VK_NULL_HANDLE;
    void* rbPtr = nullptr;
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID getAhbProps = nullptr;
    bool extOk = false;
    int fullW = 0, fullH = 0, gridW = 0, gridH = 0;
    float t = 0.5f;  // measured middle position, set per group in qualRun
    VkQueryPool queryPool = VK_NULL_HANDLE;
    double timestampPeriod = 1.0;
};

// Defined further down, next to the rest of the run code.
bool makePipeline2(Qual& q, const unsigned* spv, unsigned bytes, VkPipeline* out,
                   std::string* why);

bool qualImage(Qual& q, int w, int h, VkFormat format, VkImageUsageFlags usage, VkImage* image,
               VkDeviceMemory* mem, VkImageView* view, bool alsoSampled) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {(uint32_t) w, (uint32_t) h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = vkCreateImage(q.dev, &ci, nullptr, image);
    if (r != VK_SUCCESS) return fail("vkCreateImage (quality)", r);
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(q.dev, *image, &req);
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(q.pd, &mp);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memoryType(mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    r = vkAllocateMemory(q.dev, &ai, nullptr, mem);
    if (r != VK_SUCCESS) return fail("vkAllocateMemory (quality)", r);
    vkBindImageMemory(q.dev, *image, *mem, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = *image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    r = vkCreateImageView(q.dev, &vi, nullptr, view);
    if (r != VK_SUCCESS) return fail("vkCreateImageView (quality)", r);
    (void) alsoSampled;
    return true;
}

void qualTeardown(Qual& q) {
    if (!q.dev) {
        if (q.instance) vkDestroyInstance(q.instance, nullptr);
        return;
    }
    vkDeviceWaitIdle(q.dev);
    if (q.rbPtr) vkUnmapMemory(q.dev, q.rbMem);
    if (q.rb) vkDestroyBuffer(q.dev, q.rb, nullptr);
    if (q.rbMem) vkFreeMemory(q.dev, q.rbMem, nullptr);
    VkImageView views[] = {q.outView, q.outSampled, q.dummyView, q.fieldView[0], q.fieldView[1],
                           q.fieldView[2], q.diffView};
    for (VkImageView v : views)
        if (v) vkDestroyImageView(q.dev, v, nullptr);
    VkImage images[] = {q.out, q.dummy, q.field[0], q.field[1], q.field[2], q.diffImg};
    for (VkImage i : images)
        if (i) vkDestroyImage(q.dev, i, nullptr);
    VkDeviceMemory mems[] = {q.outMem, q.dummyMem, q.fieldMem[0], q.fieldMem[1], q.fieldMem[2],
                             q.diffMem};
    for (VkDeviceMemory m : mems)
        if (m) vkFreeMemory(q.dev, m, nullptr);
    if (q.sampler) vkDestroySampler(q.dev, q.sampler, nullptr);
    for (VkDescriptorPool p : q.pools)
        if (p) vkDestroyDescriptorPool(q.dev, p, nullptr);
    if (q.pipeLayout) vkDestroyPipelineLayout(q.dev, q.pipeLayout, nullptr);
    if (q.layout) vkDestroyDescriptorSetLayout(q.dev, q.layout, nullptr);
    if (q.warp) vkDestroyPipeline(q.dev, q.warp, nullptr);
    if (q.tiled) vkDestroyPipeline(q.dev, q.tiled, nullptr);
    if (q.diff) vkDestroyPipeline(q.dev, q.diff, nullptr);
    if (q.queryPool) vkDestroyQueryPool(q.dev, q.queryPool, nullptr);
    if (q.fence) vkDestroyFence(q.dev, q.fence, nullptr);
    if (q.pool) vkDestroyCommandPool(q.dev, q.pool, nullptr);
    vkDestroyDevice(q.dev, nullptr);
    if (q.instance) vkDestroyInstance(q.instance, nullptr);
}

bool qualCreate(Qual& q, int fullW, int fullH) {
    q.fullW = fullW;
    q.fullH = fullH;
    q.gridW = fullW / 8;
    q.gridH = fullH / 8;

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "FrameGenQuality";
    app.applicationVersion = 52;
    app.pEngineName = "FrameGenProbe";
    app.engineVersion = 52;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkResult r = vkCreateInstance(&ici, nullptr, &q.instance);
    if (r != VK_SUCCESS) return fail("vkCreateInstance (quality)", r);

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(q.instance, &count, nullptr);
    if (count == 0) {
        g_error = "no Vulkan device";
        return false;
    }
    std::vector<VkPhysicalDevice> devs(count);
    vkEnumeratePhysicalDevices(q.instance, &count, devs.data());
    q.pd = devs[0];
    vkGetPhysicalDeviceProperties(q.pd, &q.props);

    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(q.pd, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(q.pd, &qn, qs.data());
    bool found = false;
    for (uint32_t i = 0; i < qn; i++) {
        if (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            q.family = i;
            found = true;
            break;
        }
    }
    if (!found) {
        g_error = "no compute queue family";
        return false;
    }

    uint32_t en = 0;
    vkEnumerateDeviceExtensionProperties(q.pd, nullptr, &en, nullptr);
    std::vector<VkExtensionProperties> exts(en);
    vkEnumerateDeviceExtensionProperties(q.pd, nullptr, &en, exts.data());
    for (const VkExtensionProperties& e : exts) {
        if (strcmp(e.extensionName,
                   VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME) == 0) {
            q.extOk = true;
        }
    }
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = q.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    const char* names[1] = {VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = q.extOk ? 1u : 0u;
    dci.ppEnabledExtensionNames = q.extOk ? names : nullptr;
    r = vkCreateDevice(q.pd, &dci, nullptr, &q.dev);
    if (r != VK_SUCCESS) return fail("vkCreateDevice (quality)", r);
    vkGetDeviceQueue(q.dev, q.family, 0, &q.queue);
    if (q.extOk) {
        q.getAhbProps = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID) vkGetDeviceProcAddr(
                q.dev, "vkGetAndroidHardwareBufferPropertiesANDROID");
        if (!q.getAhbProps) q.extOk = false;
    }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = q.family;
    r = vkCreateCommandPool(q.dev, &pci, nullptr, &q.pool);
    if (r != VK_SUCCESS) return fail("vkCreateCommandPool (quality)", r);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = q.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    r = vkAllocateCommandBuffers(q.dev, &cai, &q.cb);
    if (r != VK_SUCCESS) return fail("vkAllocateCommandBuffers (quality)", r);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    r = vkCreateFence(q.dev, &fci, nullptr, &q.fence);
    if (r != VK_SUCCESS) return fail("vkCreateFence (quality)", r);

    q.timestampPeriod = (double) q.props.limits.timestampPeriod;
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    // 2 queries per timed frame, up to 120 timed frames.
    qpci.queryCount = 240;
    r = vkCreateQueryPool(q.dev, &qpci, nullptr, &q.queryPool);
    if (r != VK_SUCCESS) return fail("vkCreateQueryPool (quality)", r);

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    r = vkCreateSampler(q.dev, &sci, nullptr, &q.sampler);
    if (r != VK_SUCCESS) return fail("vkCreateSampler (quality)", r);

    VkDescriptorSetLayoutBinding binds[5]{};
    for (int i = 0; i < 5; i++) {
        binds[i].binding = (uint32_t) i;
        binds[i].descriptorType =
                i == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                       : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo slci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    slci.bindingCount = 5;
    slci.pBindings = binds;
    r = vkCreateDescriptorSetLayout(q.dev, &slci, nullptr, &q.layout);
    if (r != VK_SUCCESS) return fail("vkCreateDescriptorSetLayout (quality)", r);

    for (int i = 0; i < 4; i++) {
        VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8},
                                         {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4}};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.maxSets = 1;
        dpci.poolSizeCount = 2;
        dpci.pPoolSizes = sizes;
        r = vkCreateDescriptorPool(q.dev, &dpci, nullptr, &q.pools[i]);
        if (r != VK_SUCCESS) return fail("vkCreateDescriptorPool (quality)", r);
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = q.pools[i];
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &q.layout;
        r = vkAllocateDescriptorSets(q.dev, &dsai, &q.sets[i]);
        if (r != VK_SUCCESS) return fail("vkAllocateDescriptorSets (quality)", r);
    }

    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &q.layout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &range;
    r = vkCreatePipelineLayout(q.dev, &plci, nullptr, &q.pipeLayout);
    if (r != VK_SUCCESS) return fail("vkCreatePipelineLayout (quality)", r);

    std::string why;
    if (!makePipeline2(q, kWarpSpv, kWarpSpvSize, &q.warp, &why)) {
        g_error = "warp pipeline: " + why;
        return false;
    }
    if (!makePipeline2(q, kTiledSpv, kTiledSpvSize, &q.tiled, &why)) {
        g_error = "tiled pipeline: " + why;
        return false;
    }
    if (!makePipeline2(q, kDiffSpv, kDiffSpvSize, &q.diff, &why)) {
        g_error = "diff pipeline: " + why;
        return false;
    }

    const VkImageUsageFlags frameUse = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT
                                       | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!qualImage(q, fullW, fullH, VK_FORMAT_R16G16B16A16_SFLOAT, frameUse, &q.out, &q.outMem,
                   &q.outView, true)) return false;
    // A second view of the same image, so the difference pass can sample the generated frame.
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = q.out;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    r = vkCreateImageView(q.dev, &vi, nullptr, &q.outSampled);
    if (r != VK_SUCCESS) return fail("vkCreateImageView (quality sampled)", r);

    if (!qualImage(q, 1, 1, VK_FORMAT_R16G16B16A16_SFLOAT,
                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &q.dummy,
                   &q.dummyMem, &q.dummyView, false)) return false;
    const int div[3] = {2, 4, 8};
    for (int i = 0; i < 3; i++) {
        if (!qualImage(q, fullW / div[i], fullH / div[i], VK_FORMAT_R16G16_SFLOAT,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT
                       | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &q.field[i], &q.fieldMem[i],
                       &q.fieldView[i], false)) return false;
    }
    if (!qualImage(q, q.gridW, q.gridH, VK_FORMAT_R16G16B16A16_SFLOAT,
                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &q.diffImg,
                   &q.diffMem, &q.diffView, false)) return false;

    const VkDeviceSize rbSize = (VkDeviceSize) q.gridW * q.gridH * 8 + 4096;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = rbSize;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    r = vkCreateBuffer(q.dev, &bci, nullptr, &q.rb);
    if (r != VK_SUCCESS) return fail("vkCreateBuffer (quality)", r);
    VkMemoryRequirements breq{};
    vkGetBufferMemoryRequirements(q.dev, q.rb, &breq);
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(q.pd, &mp);
    VkMemoryAllocateInfo bai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    bai.allocationSize = breq.size;
    bai.memoryTypeIndex = memoryType(mp, breq.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                     | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    r = vkAllocateMemory(q.dev, &bai, nullptr, &q.rbMem);
    if (r != VK_SUCCESS) return fail("vkAllocateMemory (quality readback)", r);
    vkBindBufferMemory(q.dev, q.rb, q.rbMem, 0);
    r = vkMapMemory(q.dev, q.rbMem, 0, VK_WHOLE_SIZE, 0, &q.rbPtr);
    if (r != VK_SUCCESS) return fail("vkMapMemory (quality readback)", r);

    // Clear the stand-in, and put every helper image in the layout the sets name.
    vkResetCommandBuffer(q.cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    r = vkBeginCommandBuffer(q.cb, &bi);
    if (r != VK_SUCCESS) return fail("vkBeginCommandBuffer (quality)", r);
    barrierTo(q.cb, q.dummy, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
              VK_ACCESS_TRANSFER_WRITE_BIT);
    VkClearColorValue zero{};
    VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(q.cb, q.dummy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
    barrierTo(q.cb, q.dummy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_ACCESS_SHADER_READ_BIT);
    barrierTo(q.cb, q.out, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
              VK_ACCESS_SHADER_WRITE_BIT);
    for (int i = 0; i < 3; i++) {
        barrierTo(q.cb, q.field[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    barrierTo(q.cb, q.diffImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
              VK_ACCESS_SHADER_WRITE_BIT);
    r = vkEndCommandBuffer(q.cb);
    if (r != VK_SUCCESS) return fail("vkEndCommandBuffer (quality)", r);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &q.cb;
    r = vkQueueSubmit(q.queue, 1, &si, q.fence);
    if (r == VK_SUCCESS) r = vkWaitForFences(q.dev, 1, &q.fence, VK_TRUE, 5000000000ull);
    vkResetFences(q.dev, 1, &q.fence);
    return r == VK_SUCCESS;
}

}  // namespace

namespace {

bool makePipeline2(Qual& q, const unsigned* spv, unsigned bytes, VkPipeline* out,
                   std::string* why) {
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = bytes;
    smci.pCode = spv;
    VkShaderModule module = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(q.dev, &smci, nullptr, &module);
    if (r != VK_SUCCESS) {
        *why = "vkCreateShaderModule " + std::to_string((int) r);
        return false;
    }
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = module;
    cpci.stage.pName = "main";
    cpci.layout = q.pipeLayout;
    r = vkCreateComputePipelines(q.dev, VK_NULL_HANDLE, 1, &cpci, nullptr, out);
    vkDestroyShaderModule(q.dev, module, nullptr);
    if (r != VK_SUCCESS) {
        *why = "vkCreateComputePipelines " + std::to_string((int) r);
        return false;
    }
    return true;
}

/** Imports one capture buffer as a sampled image with no copy. */
bool qualImport(Qual& q, AHardwareBuffer* buf, VkImage* image, VkDeviceMemory* mem,
                VkImageView* view) {
    if (!q.extOk) {
        g_error = "device extension VK_ANDROID_external_memory_android_hardware_buffer is missing";
        return false;
    }
    VkAndroidHardwareBufferFormatPropertiesANDROID fp{
            VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
    VkAndroidHardwareBufferPropertiesANDROID p{
            VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    p.pNext = &fp;
    VkResult r = q.getAhbProps(q.dev, buf, &p);
    if (r != VK_SUCCESS) return fail("vkGetAndroidHardwareBufferPropertiesANDROID (quality)", r);
    if (fp.format == VK_FORMAT_UNDEFINED) {
        g_error = "the buffer has an external format " + std::to_string(fp.externalFormat);
        return false;
    }
    AHardwareBuffer_Desc d{};
    AHardwareBuffer_describe(buf, &d);

    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.pNext = &ext;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fp.format;
    ci.extent = {d.width, d.height, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    r = vkCreateImage(q.dev, &ci, nullptr, image);
    if (r != VK_SUCCESS) return fail("vkCreateImage (quality capture)", r);

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(q.dev, *image, &req);
    VkImportAndroidHardwareBufferInfoANDROID import{
            VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
    import.buffer = buf;
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.image = *image;
    ded.pNext = &import;
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(q.pd, &mp);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &ded;
    ai.allocationSize = p.allocationSize;
    ai.memoryTypeIndex = memoryType(mp, req.memoryTypeBits & p.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    r = vkAllocateMemory(q.dev, &ai, nullptr, mem);
    if (r != VK_SUCCESS) {
        vkDestroyImage(q.dev, *image, nullptr);
        return fail("vkAllocateMemory (quality capture)", r);
    }
    r = vkBindImageMemory(q.dev, *image, *mem, 0);
    if (r != VK_SUCCESS) {
        vkFreeMemory(q.dev, *mem, nullptr);
        vkDestroyImage(q.dev, *image, nullptr);
        return fail("vkBindImageMemory (quality capture)", r);
    }
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = *image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fp.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    r = vkCreateImageView(q.dev, &vi, nullptr, view);
    if (r != VK_SUCCESS) {
        vkFreeMemory(q.dev, *mem, nullptr);
        vkDestroyImage(q.dev, *image, nullptr);
        return fail("vkCreateImageView (quality capture)", r);
    }
    return true;
}

void qualWrite(Qual& q, VkDescriptorSet set, VkImageView s0, VkImageView s1, VkImageView storage,
               VkImageView s3, VkImageView s4) {
    VkDescriptorImageInfo info[5] = {
            {q.sampler, s0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {q.sampler, s1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {nullptr, storage, VK_IMAGE_LAYOUT_GENERAL},
            {q.sampler, s3, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {q.sampler, s4, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    };
    VkWriteDescriptorSet w[5]{};
    for (int i = 0; i < 5; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set;
        w[i].dstBinding = (uint32_t) i;
        w[i].descriptorCount = 1;
        w[i].descriptorType =
                i == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                       : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[i].pImageInfo = &info[i];
    }
    vkUpdateDescriptorSets(q.dev, 5, w, 0, nullptr);
}

void qualRecord(Qual& q, VkPipeline pipe, VkDescriptorSet set, int gw, int gh, int radius,
                int mode, int taps) {
    vkCmdBindPipeline(q.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(q.cb, VK_PIPELINE_BIND_POINT_COMPUTE, q.pipeLayout, 0, 1, &set, 0,
                            nullptr);
    Push push{(float) q.fullW, (float) q.fullH, (float) gw, (float) gh, q.t, radius, mode, taps};
    vkCmdPushConstants(q.cb, q.pipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    vkCmdDispatch(q.cb, (uint32_t) ((gw + 7) / 8), (uint32_t) ((gh + 7) / 8), 1);
}

bool qualSubmit(Qual& q, double* ms) {
    VkResult r = vkEndCommandBuffer(q.cb);
    if (r != VK_SUCCESS) return fail("vkEndCommandBuffer (quality run)", r);
    auto t0 = std::chrono::steady_clock::now();
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &q.cb;
    r = vkQueueSubmit(q.queue, 1, &si, q.fence);
    if (r == VK_SUCCESS) r = vkWaitForFences(q.dev, 1, &q.fence, VK_TRUE, 5000000000ull);
    auto t1 = std::chrono::steady_clock::now();
    vkResetFences(q.dev, 1, &q.fence);
    if (r != VK_SUCCESS) return fail("quality submit", r);
    if (ms) *ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return true;
}

bool qualBegin(Qual& q) {
    vkResetCommandBuffer(q.cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult r = vkBeginCommandBuffer(q.cb, &bi);
    if (r != VK_SUCCESS) return fail("vkBeginCommandBuffer (quality run)", r);
    return true;
}

/** Runs the chain once: coarse (when the plan has one), refine, warp. queryBase < 0 disables GPU timing. */
void qualChain(Qual& q, int plan, int queryBase) {
    const Plan& p = kPlans[plan];
    int cw = q.fullW / 8, ch = q.fullH / 8;
    int fw = q.fullW / 4, fh = q.fullH / 4;
    if (q.queryPool && queryBase >= 0) {
        vkCmdResetQueryPool(q.cb, q.queryPool, (uint32_t) queryBase, 2);
        vkCmdWriteTimestamp(q.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, q.queryPool,
                           (uint32_t) queryBase);
    }
    if (p.twoLevel) {
        qualRecord(q, q.tiled, q.sets[2], cw, ch, p.coarseRadius, 0, p.coarseTaps);
        passBarrier(q.cb);
    }
    if (!p.fade) {
        qualRecord(q, q.tiled, q.sets[0], fw, fh, p.fineRadius, p.twoLevel ? 1 : 0, p.fineTaps);
        passBarrier(q.cb);
    }
    qualRecord(q, q.warp, q.sets[1], q.fullW, q.fullH, 0, 0, 1);
    if (q.queryPool && queryBase >= 0) {
        vkCmdWriteTimestamp(q.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, q.queryPool,
                           (uint32_t) (queryBase + 1));
    }
}

/** Mean absolute difference of the difference image, in 0..1 per channel. */
bool qualDiff(Qual& q, VkImageView gen, VkImageView real, double* mean) {
    qualWrite(q, q.sets[3], gen, real, q.diffView, q.dummyView, q.dummyView);
    if (!qualBegin(q)) return false;
    qualRecord(q, q.diff, q.sets[3], q.gridW, q.gridH, 0, 0, 0);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(q.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {(uint32_t) q.gridW, (uint32_t) q.gridH, 1};
    vkCmdCopyImageToBuffer(q.cb, q.diffImg, VK_IMAGE_LAYOUT_GENERAL, q.rb, 1, &region);
    if (!qualSubmit(q, nullptr)) return false;

    const uint16_t* h = (const uint16_t*) q.rbPtr;
    double sum = 0;
    const int cells = q.gridW * q.gridH;
    for (int i = 0; i < cells; i++) sum += halfToFloat(h[i * 4]);
    *mean = cells > 0 ? sum / cells : 0.0;
    return true;
}

/** One triple: A, B, C. Fills the score. */
bool qualRun(Qual& q, AHardwareBuffer* hbA, AHardwareBuffer* hbB, AHardwareBuffer* hbC,
             int frames, Score* out) {
    VkImage img[3] = {};
    VkDeviceMemory mem[3] = {};
    VkImageView view[3] = {};
    AHardwareBuffer* bufs[3] = {hbA, hbB, hbC};
    for (int i = 0; i < 3; i++) {
        if (!qualImport(q, bufs[i], &img[i], &mem[i], &view[i])) {
            for (int j = 0; j < i; j++) {
                vkDestroyImageView(q.dev, view[j], nullptr);
                vkFreeMemory(q.dev, mem[j], nullptr);
                vkDestroyImage(q.dev, img[j], nullptr);
            }
            return false;
        }
    }
    // Bring the three captures into the sampled layout the sets name.
    if (!qualBegin(q)) return false;
    for (int i = 0; i < 3; i++) {
        barrierTo(q.cb, img[i], VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_READ_BIT);
    }
    bool ok = qualSubmit(q, nullptr);

    if (ok) {
        // How much the scene moved between the first and the third frame, and how far the middle
        // frame sits along that move. v48: three capture calls do not arrive at equal time gaps, so
        // B is often not at 0.5. Measuring t from the pictures keeps the chain honest.
        ok = qualDiff(q, view[2], view[0], &out->motion);
        if (ok) ok = qualDiff(q, view[1], view[0], &out->middle);
        if (ok) {
            double t = out->motion > 1e-6 ? out->middle / out->motion : 0.5;
            out->t = t < 0.05 ? 0.05 : (t > 0.95 ? 0.95 : t);
            q.t = (float) out->t;
        }
    }

    for (int plan = 0; plan < 5 && ok; plan++) {
        const Plan& p = kPlans[plan];
        qualWrite(q, q.sets[0], view[0], view[2], q.fieldView[1], q.dummyView,
                  p.twoLevel ? q.fieldView[2] : q.dummyView);
        qualWrite(q, q.sets[1], view[0], view[2], q.outView, q.dummyView,
                  p.fade ? q.dummyView : q.fieldView[1]);
        qualWrite(q, q.sets[2], view[0], view[2], q.fieldView[2], q.dummyView, q.dummyView);

        // One run for the picture, then the timed runs.
        if (!qualBegin(q)) { ok = false; break; }
        qualChain(q, plan, -1);
        if (!qualSubmit(q, nullptr)) { ok = false; break; }
        ok = qualDiff(q, q.outSampled, view[1], &out->mae[plan]);
        if (!ok) break;

        std::vector<double> times;
        for (int i = 0; i < frames; i++) {
            if (!qualBegin(q)) { ok = false; break; }
            qualChain(q, plan, i * 2);
            double ms = 0;
            if (!qualSubmit(q, &ms)) { ok = false; break; }
            if (i >= 3) times.push_back(ms);
        }
        std::sort(times.begin(), times.end());
        out->p50[plan] = times.empty() ? 0 : times[times.size() / 2];
        out->p95[plan] = times.empty() ? 0 : times[(size_t) ((times.size() - 1) * 0.95)];
        out->frames = (int) times.size();

        // GPU-only time per timed frame, from the timestamp queries.
        if (q.queryPool && frames > 0) {
            std::vector<uint64_t> ts((size_t) frames * 2);
            VkResult rr = vkGetQueryPoolResults(q.dev, q.queryPool, 0, (uint32_t) (frames * 2),
                                                ts.size() * sizeof(uint64_t), ts.data(),
                                                sizeof(uint64_t),
                                                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            if (rr == VK_SUCCESS) {
                std::vector<double> gtimes;
                for (int i = 3; i < frames; i++) {
                    uint64_t a = ts[(size_t) i * 2];
                    uint64_t b = ts[(size_t) i * 2 + 1];
                    if (b > a) gtimes.push_back((double) (b - a) * q.timestampPeriod / 1e6);
                }
                std::sort(gtimes.begin(), gtimes.end());
                out->gpuP50[plan] = gtimes.empty() ? 0 : gtimes[gtimes.size() / 2];
                out->gpuP95[plan] =
                        gtimes.empty() ? 0 : gtimes[(size_t) ((gtimes.size() - 1) * 0.95)];
            }
        }
    }

    for (int i = 0; i < 3; i++) {
        vkDestroyImageView(q.dev, view[i], nullptr);
        vkFreeMemory(q.dev, mem[i], nullptr);
        vkDestroyImage(q.dev, img[i], nullptr);
    }
    return ok;
}

}  // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_dev_framegen_probe_GpuBridge_nativeQualityInit(JNIEnv*, jclass, jint fullW, jint fullH) {
    Qual* q = new Qual();
    g_error.clear();
    if (!qualCreate(*q, fullW > 0 ? fullW : 720, fullH > 0 ? fullH : 1600)) {
        qualTeardown(*q);
        delete q;
        return 0;
    }
    return (jlong) (intptr_t) q;
}

extern "C" JNIEXPORT jstring JNICALL
Java_dev_framegen_probe_GpuBridge_nativeQualityReport(JNIEnv* env, jclass, jlong handle) {
    Qual* q = (Qual*) (intptr_t) handle;
    if (!q) return env->NewStringUTF("no context");
    std::string t = line("quality device: %s, AHB import %s\n", q->props.deviceName,
                         q->extOk ? "yes" : "no");
    return env->NewStringUTF(t.c_str());
}

extern "C" JNIEXPORT jint JNICALL
Java_dev_framegen_probe_GpuBridge_nativeQualityRun(JNIEnv* env, jclass, jlong handle,
                                                   jobject hbA, jobject hbB, jobject hbC,
                                                   jint frames, jintArray costArray,
                                                   jfloatArray maeArray) {
    Qual* q = (Qual*) (intptr_t) handle;
    if (!q) return -1;
    AHardwareBuffer* a = AHardwareBuffer_fromHardwareBuffer(env, hbA);
    AHardwareBuffer* b = AHardwareBuffer_fromHardwareBuffer(env, hbB);
    AHardwareBuffer* c = AHardwareBuffer_fromHardwareBuffer(env, hbC);
    if (!a || !b || !c) {
        g_error = "AHardwareBuffer_fromHardwareBuffer returned null";
        return -1;
    }
    Score s{};
    if (!qualRun(*q, a, b, c, frames > 0 ? frames : 0, &s)) {
        return -3;
    }
    int cost[20] = {0};
    for (int i = 0; i < 5; i++) {
        cost[i * 4] = (int) (s.p50[i] * 1000.0);
        cost[i * 4 + 1] = (int) (s.p95[i] * 1000.0);
        cost[i * 4 + 2] = (int) (s.gpuP50[i] * 1000.0);
        cost[i * 4 + 3] = (int) (s.gpuP95[i] * 1000.0);
    }
    float mae[7] = {(float) s.motion, (float) s.mae[0], (float) s.mae[1], (float) s.mae[2],
                    (float) s.mae[3], (float) s.mae[4], (float) s.t};
    env->SetIntArrayRegion(costArray, 0, 20, cost);
    env->SetFloatArrayRegion(maeArray, 0, 7, mae);
    return s.frames > 0 ? s.frames : 1;
}

extern "C" JNIEXPORT jstring JNICALL
Java_dev_framegen_probe_GpuBridge_nativeQualityLastError(JNIEnv* env, jclass) {
    return env->NewStringUTF(g_error.c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_dev_framegen_probe_GpuBridge_nativeQualityRelease(JNIEnv*, jclass, jlong handle) {
    Qual* q = (Qual*) (intptr_t) handle;
    if (!q) return;
    qualTeardown(*q);
    delete q;
}

// ------------------------------------------------------------------ driver report (v47)
// v45 deleted probe.cpp, and the Vulkan driver report lived there. The v46 run showed the gap:
// 02-vulkan.txt held only an UnsatisfiedLinkError. This puts the report back, next to the bench.
extern "C" JNIEXPORT jstring JNICALL
Java_dev_framegen_probe_GpuBridge_nativeVulkanReport(JNIEnv* env, jclass) {
    std::string out = "Vulkan capability probe (v52)\n\n";
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "FrameGenReport";
    app.applicationVersion = 52;
    app.pEngineName = "FrameGenProbe";
    app.engineVersion = 52;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    VkResult r = vkCreateInstance(&ici, nullptr, &instance);
    if (r != VK_SUCCESS) {
        return env->NewStringUTF((out + "vkCreateInstance failed: " + std::to_string((int) r)
                                 + "\n").c_str());
    }
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    if (count == 0) {
        vkDestroyInstance(instance, nullptr);
        return env->NewStringUTF((out + "no Vulkan device\n").c_str());
    }
    std::vector<VkPhysicalDevice> devs(count);
    vkEnumeratePhysicalDevices(instance, &count, devs.data());

    for (uint32_t d = 0; d < count; d++) {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(devs[d], &p);
        VkPhysicalDeviceFeatures f{};
        vkGetPhysicalDeviceFeatures(devs[d], &f);
        out += line("Device %u: %s\n", d, p.deviceName);
        out += line("  Vulkan API: %u.%u.%u, driver version 0x%08x, vendor 0x%04x, device 0x%08x\n",
                    VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion),
                    VK_API_VERSION_PATCH(p.apiVersion), p.driverVersion, p.vendorID, p.deviceID);
        out += line("  features: shaderInt16=%s shaderInt64=%s shaderFloat64=%s "
                    "shaderStorageImageWriteWithoutFormat=%s\n",
                    f.shaderInt16 ? "yes" : "no", f.shaderInt64 ? "yes" : "no",
                    f.shaderFloat64 ? "yes" : "no",
                    f.shaderStorageImageWriteWithoutFormat ? "yes" : "no");

        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qn, qs.data());
        for (uint32_t q = 0; q < qn; q++) {
            out += line("  queue family %u: %u queues, compute=%s graphics=%s\n", q, qs[q].queueCount,
                        (qs[q].queueFlags & VK_QUEUE_COMPUTE_BIT) ? "yes" : "no",
                        (qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) ? "yes" : "no");
        }
        out += line("  limits: maxComputeWorkGroupInvocations=%u maxComputeSharedMemorySize=%u "
                    "maxStorageBufferRange=%u\n",
                    p.limits.maxComputeWorkGroupInvocations,
                    p.limits.maxComputeSharedMemorySize, p.limits.maxStorageBufferRange);

        std::vector<std::string> names;
        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(devs[d], nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> exts(en);
        vkEnumerateDeviceExtensionProperties(devs[d], nullptr, &en, exts.data());
        for (const VkExtensionProperties& e : exts) names.push_back(e.extensionName);
        auto has = [&names](const char* n) {
            for (const std::string& s : names)
                if (s == n) return true;
            return false;
        };
        out += line("  device extensions: %u\n", (unsigned) names.size());
        struct Check {
            const char* name;
            const char* note;
        };
        const Check checks[] = {
                {VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, "null descriptors"},
                {VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME, "FP16 shader path"},
                {VK_KHR_16BIT_STORAGE_EXTENSION_NAME, "FP16 storage buffers"},
                {VK_KHR_8BIT_STORAGE_EXTENSION_NAME, "8-bit storage buffers"},
                {VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, "pacing without a stall"},
                {VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, "cheap barriers"},
                {VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME, "bindless textures"},
                {VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
                 "import a captured buffer"},
                {VK_KHR_SWAPCHAIN_EXTENSION_NAME, "present a generated frame"},
                {VK_KHR_PRESENT_WAIT_EXTENSION_NAME, "wait for a named present"},
                {VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, "share an imported buffer"},
                {VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, "render without a framebuffer"},
                {VK_KHR_COPY_COMMANDS_2_EXTENSION_NAME, "image copies"},
        };
        for (const Check& c : checks) {
            out += line("  %s: %s  (%s)\n", c.name, has(c.name) ? "yes" : "no", c.note);
        }
        out += "\n";
    }
    vkDestroyInstance(instance, nullptr);
    return env->NewStringUTF(out.c_str());
}

// ------------------------------------------------------------------ M4 present (one frame)
extern "C" JNIEXPORT jstring JNICALL
Java_dev_framegen_probe_GpuBridge_nativeOverlayPresentOnce(JNIEnv* env, jclass, jobject surface) {
    std::string out;
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    if (!window) {
        return env->NewStringUTF("ANativeWindow_fromSurface failed");
    }
    int w = ANativeWindow_getWidth(window);
    int h = ANativeWindow_getHeight(window);
    if (w <= 0 || h <= 0) { w = 720; h = 1600; }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "FrameGenPresent";
    app.applicationVersion = 55;
    app.apiVersion = VK_API_VERSION_1_1;

    const char* instExts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instExts;
    VkInstance instance = VK_NULL_HANDLE;
    VkResult r = vkCreateInstance(&ici, nullptr, &instance);
    if (r != VK_SUCCESS) {
        ANativeWindow_release(window);
        return env->NewStringUTF(("vkCreateInstance failed " + std::to_string((int)r)).c_str());
    }

    uint32_t pc = 0;
    vkEnumeratePhysicalDevices(instance, &pc, nullptr);
    if (pc == 0) {
        vkDestroyInstance(instance, nullptr);
        ANativeWindow_release(window);
        return env->NewStringUTF("no physical device");
    }
    std::vector<VkPhysicalDevice> devs(pc);
    vkEnumeratePhysicalDevices(instance, &pc, devs.data());

    // pick first device with graphics queue and swapchain support
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t qfi = 0;
    for (uint32_t d = 0; d < pc && phys == VK_NULL_HANDLE; d++) {
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qn, qs.data());
        for (uint32_t q = 0; q < qn; q++) {
            if (qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                // check swapchain support
                uint32_t extCount = 0;
                vkEnumerateDeviceExtensionProperties(devs[d], nullptr, &extCount, nullptr);
                std::vector<VkExtensionProperties> exts(extCount);
                vkEnumerateDeviceExtensionProperties(devs[d], nullptr, &extCount, exts.data());
                bool hasSwap = false;
                for (auto& e : exts) if (std::string(e.extensionName) == VK_KHR_SWAPCHAIN_EXTENSION_NAME) hasSwap = true;
                if (hasSwap) { phys = devs[d]; qfi = q; break; }
            }
        }
    }
    if (phys == VK_NULL_HANDLE) {
        vkDestroyInstance(instance, nullptr);
        ANativeWindow_release(window);
        return env->NewStringUTF("no device with swapchain");
    }

    const char* devExts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qfi;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = devExts;
    VkDevice dev = VK_NULL_HANDLE;
    r = vkCreateDevice(phys, &dci, nullptr, &dev);
    if (r != VK_SUCCESS) {
        vkDestroyInstance(instance, nullptr);
        ANativeWindow_release(window);
        return env->NewStringUTF(("vkCreateDevice failed " + std::to_string((int)r)).c_str());
    }
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, qfi, 0, &queue);

    VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    sci.window = window;
    VkSurfaceKHR surfaceK = VK_NULL_HANDLE;
    auto vkCreateAndroidSurfaceKHR = (PFN_vkCreateAndroidSurfaceKHR) vkGetInstanceProcAddr(instance, "vkCreateAndroidSurfaceKHR");
    r = vkCreateAndroidSurfaceKHR(instance, &sci, nullptr, &surfaceK);
    if (r != VK_SUCCESS) {
        vkDestroyDevice(dev, nullptr);
        vkDestroyInstance(instance, nullptr);
        ANativeWindow_release(window);
        return env->NewStringUTF(("vkCreateAndroidSurfaceKHR failed " + std::to_string((int)r)).c_str());
    }

    // surface formats
    uint32_t fc = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surfaceK, &fc, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fc);
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surfaceK, &fc, formats.data());
    VkSurfaceFormatKHR fmt = formats.empty() ? VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR} : formats[0];
    for (auto& f : formats) if (f.format == VK_FORMAT_B8G8R8A8_UNORM) { fmt = f; break; }

    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surfaceK, &caps);
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFF) { extent.width = (uint32_t)w; extent.height = (uint32_t)h; }
    if (extent.width == 0) extent.width = 720;
    if (extent.height == 0) extent.height = 1600;

    uint32_t pmc = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surfaceK, &pmc, nullptr);
    std::vector<VkPresentModeKHR> pms(pmc);
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surfaceK, &pmc, pms.data());
    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
    for (auto m : pms) if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) { pm = m; break; }

    VkSwapchainCreateInfoKHR swci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    swci.surface = surfaceK;
    swci.minImageCount = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && swci.minImageCount > caps.maxImageCount) swci.minImageCount = caps.maxImageCount;
    swci.imageFormat = fmt.format;
    swci.imageColorSpace = fmt.colorSpace;
    swci.imageExtent = extent;
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = caps.currentTransform;
    swci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
        swci.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    swci.presentMode = pm;
    swci.clipped = VK_TRUE;
    VkSwapchainKHR swap = VK_NULL_HANDLE;
    r = vkCreateSwapchainKHR(dev, &swci, nullptr, &swap);
    if (r != VK_SUCCESS) {
        vkDestroySurfaceKHR(instance, surfaceK, nullptr);
        vkDestroyDevice(dev, nullptr);
        vkDestroyInstance(instance, nullptr);
        ANativeWindow_release(window);
        return env->NewStringUTF(("vkCreateSwapchainKHR failed " + std::to_string((int)r)).c_str());
    }

    uint32_t imgCount = 0;
    vkGetSwapchainImagesKHR(dev, swap, &imgCount, nullptr);
    std::vector<VkImage> images(imgCount);
    vkGetSwapchainImagesKHR(dev, swap, &imgCount, images.data());

    // command pool
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = qfi;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(dev, &cpci, nullptr, &pool);
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(dev, &cbai, &cb);

    // semaphores/fence
    VkSemaphoreCreateInfo sci2{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore imgSem = VK_NULL_HANDLE, renSem = VK_NULL_HANDLE;
    vkCreateSemaphore(dev, &sci2, nullptr, &imgSem);
    vkCreateSemaphore(dev, &sci2, nullptr, &renSem);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VkFence fence = VK_NULL_HANDLE;
    vkCreateFence(dev, &fci, nullptr, &fence);

    // present one frame
    uint32_t idx = 0;
    r = vkAcquireNextImageKHR(dev, swap, UINT64_MAX, imgSem, VK_NULL_HANDLE, &idx);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        out = "acquire failed " + std::to_string((int)r);
    } else {
        vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX);
        vkResetFences(dev, 1, &fence);
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb, &bi);

        VkImageMemoryBarrier b1{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b1.srcAccessMask = 0;
        b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.image = images[idx];
        b1.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b1.subresourceRange.levelCount = 1;
        b1.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b1);

        VkClearColorValue color{{0.1f, 0.4f, 0.8f, 1.0f}};
        VkImageSubresourceRange range{};
        range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        range.levelCount = 1;
        range.layerCount = 1;
        vkCmdClearColorImage(cb, images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);

        VkImageMemoryBarrier b2{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b2.dstAccessMask = 0;
        b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b2.image = images[idx];
        b2.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b2.subresourceRange.levelCount = 1;
        b2.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b2);

        vkEndCommandBuffer(cb);

        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &imgSem;
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        si.pWaitDstStageMask = &waitStage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &renSem;
        r = vkQueueSubmit(queue, 1, &si, fence);
        if (r != VK_SUCCESS) out = "submit failed " + std::to_string((int)r);

        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &renSem;
        pi.swapchainCount = 1;
        pi.pSwapchains = &swap;
        pi.pImageIndices = &idx;
        r = vkQueuePresentKHR(queue, &pi);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            if (out.empty()) out = "present failed " + std::to_string((int)r);
        }
        vkDeviceWaitIdle(dev);
        if (out.empty()) out = "present ok: " + std::to_string(extent.width) + "x" + std::to_string(extent.height);
    }

    // cleanup
    vkDestroyFence(dev, fence, nullptr);
    vkDestroySemaphore(dev, renSem, nullptr);
    vkDestroySemaphore(dev, imgSem, nullptr);
    vkDestroyCommandPool(dev, pool, nullptr);
    vkDestroySwapchainKHR(dev, swap, nullptr);
    vkDestroySurfaceKHR(instance, surfaceK, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(instance, nullptr);
    ANativeWindow_release(window);
    return env->NewStringUTF(out.c_str());
}
// ------------------------------------------------------------------ M4 present (continuous loop) v60
// Real one-level r1 frame generation to the swapchain.
extern "C" JNIEXPORT jstring JNICALL
Java_dev_framegen_probe_GpuBridge_nativeOverlayPresentLoop(JNIEnv* env, jclass, jobject surface, jint seconds) {
    std::string out;
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    if (!window) return env->NewStringUTF("ANativeWindow_fromSurface failed");
    int w = ANativeWindow_getWidth(window);
    int h = ANativeWindow_getHeight(window);
    if (w <= 0 || h <= 0) { w = 720; h = 1600; }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "FrameGenPresentLoop";
    app.applicationVersion = 60;
    app.apiVersion = VK_API_VERSION_1_1;
    const char* instExts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instExts;
    VkInstance instance = VK_NULL_HANDLE;
    VkResult r = vkCreateInstance(&ici, nullptr, &instance);
    if (r != VK_SUCCESS) { ANativeWindow_release(window); return env->NewStringUTF((std::string("vkCreateInstance failed ") + std::to_string((int)r)).c_str()); }

    uint32_t pc = 0;
    vkEnumeratePhysicalDevices(instance, &pc, nullptr);
    if (pc == 0) { vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF("no physical device"); }
    std::vector<VkPhysicalDevice> devs(pc);
    vkEnumeratePhysicalDevices(instance, &pc, devs.data());

    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t qfi = 0;
    for (uint32_t d = 0; d < pc && phys == VK_NULL_HANDLE; d++) {
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qn, qs.data());
        for (uint32_t q = 0; q < qn; q++) {
            if (qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                uint32_t extCount = 0;
                vkEnumerateDeviceExtensionProperties(devs[d], nullptr, &extCount, nullptr);
                std::vector<VkExtensionProperties> exts(extCount);
                vkEnumerateDeviceExtensionProperties(devs[d], nullptr, &extCount, exts.data());
                bool hasSwap = false;
                for (auto& e : exts) if (std::string(e.extensionName) == VK_KHR_SWAPCHAIN_EXTENSION_NAME) hasSwap = true;
                if (hasSwap) { phys = devs[d]; qfi = q; break; }
            }
        }
    }
    if (phys == VK_NULL_HANDLE) { vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF("no device with swapchain"); }

    const char* devExts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qfi; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = devExts;
    VkDevice dev = VK_NULL_HANDLE;
    r = vkCreateDevice(phys, &dci, nullptr, &dev);
    if (r != VK_SUCCESS) { vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF((std::string("vkCreateDevice failed ") + std::to_string((int)r)).c_str()); }
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, qfi, 0, &queue);

    VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    sci.window = window;
    VkSurfaceKHR surfaceK = VK_NULL_HANDLE;
    auto vkCreateAndroidSurfaceKHR = (PFN_vkCreateAndroidSurfaceKHR) vkGetInstanceProcAddr(instance, "vkCreateAndroidSurfaceKHR");
    r = vkCreateAndroidSurfaceKHR(instance, &sci, nullptr, &surfaceK);
    if (r != VK_SUCCESS) { vkDestroyDevice(dev, nullptr); vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF((std::string("vkCreateAndroidSurfaceKHR failed ") + std::to_string((int)r)).c_str()); }

    uint32_t fc = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surfaceK, &fc, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fc);
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surfaceK, &fc, formats.data());
    VkSurfaceFormatKHR fmt = formats.empty() ? VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR} : formats[0];
    for (auto& f : formats) if (f.format == VK_FORMAT_B8G8R8A8_UNORM) { fmt = f; break; }

    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surfaceK, &caps);
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFF) { extent.width = (uint32_t)w; extent.height = (uint32_t)h; }
    if (extent.width == 0) extent.width = 720;
    if (extent.height == 0) extent.height = 1600;
    int fullW = (int)extent.width;
    int fullH = (int)extent.height;

    uint32_t pmc = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surfaceK, &pmc, nullptr);
    std::vector<VkPresentModeKHR> pms(pmc);
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surfaceK, &pmc, pms.data());
    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
    for (auto m : pms) if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) { pm = m; break; }

    VkSwapchainCreateInfoKHR swci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    swci.surface = surfaceK;
    swci.minImageCount = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && swci.minImageCount > caps.maxImageCount) swci.minImageCount = caps.maxImageCount;
    swci.imageFormat = fmt.format;
    swci.imageColorSpace = fmt.colorSpace;
    swci.imageExtent = extent;
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = caps.currentTransform;
    swci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
        swci.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    swci.presentMode = pm;
    swci.clipped = VK_TRUE;
    VkSwapchainKHR swap = VK_NULL_HANDLE;
    r = vkCreateSwapchainKHR(dev, &swci, nullptr, &swap);
    if (r != VK_SUCCESS) { vkDestroySurfaceKHR(instance, surfaceK, nullptr); vkDestroyDevice(dev, nullptr); vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF((std::string("vkCreateSwapchainKHR failed ") + std::to_string((int)r)).c_str()); }

    uint32_t imgCount = 0;
    vkGetSwapchainImagesKHR(dev, swap, &imgCount, nullptr);
    std::vector<VkImage> images(imgCount);
    vkGetSwapchainImagesKHR(dev, swap, &imgCount, images.data());

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = qfi;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(dev, &cpci, nullptr, &pool);
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(dev, &cbai, &cb);

    VkSemaphoreCreateInfo sci2{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore imgSem = VK_NULL_HANDLE, renSem = VK_NULL_HANDLE;
    vkCreateSemaphore(dev, &sci2, nullptr, &imgSem);
    vkCreateSemaphore(dev, &sci2, nullptr, &renSem);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VkFence fence = VK_NULL_HANDLE;
    vkCreateFence(dev, &fci, nullptr, &fence);

    // --- compute resources for one-level r1 ---
    VkSampler sampler = VK_NULL_HANDLE;
    {
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = VK_FILTER_LINEAR;
        sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkCreateSampler(dev, &sci, nullptr, &sampler);
    }

    auto makeImg = [&](int iw, int ih, VkFormat fmt, VkImageUsageFlags usage, VkImage* img, VkDeviceMemory* mem, VkImageView* view) {
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmt;
        ci.extent = {(uint32_t)iw, (uint32_t)ih, 1};
        ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(dev, &ci, nullptr, img) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(dev, *img, &req);
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(phys, &mp);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = 0;
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
            if ((req.memoryTypeBits & (1u<<i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) { ai.memoryTypeIndex = i; break; }
        }
        if (vkAllocateMemory(dev, &ai, nullptr, mem) != VK_SUCCESS) return false;
        if (vkBindImageMemory(dev, *img, *mem, 0) != VK_SUCCESS) return false;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = *img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(dev, &vi, nullptr, view) != VK_SUCCESS) return false;
        return true;
    };

    VkImage prevImg = VK_NULL_HANDLE, curImg = VK_NULL_HANDLE, outImg = VK_NULL_HANDLE, fieldImg = VK_NULL_HANDLE, dummyImg = VK_NULL_HANDLE;
    VkDeviceMemory prevMem = VK_NULL_HANDLE, curMem = VK_NULL_HANDLE, outMem = VK_NULL_HANDLE, fieldMem = VK_NULL_HANDLE, dummyMem = VK_NULL_HANDLE;
    VkImageView prevView = VK_NULL_HANDLE, curView = VK_NULL_HANDLE, outView = VK_NULL_HANDLE, fieldView = VK_NULL_HANDLE, dummyView = VK_NULL_HANDLE;
    int dur = 0;
    std::chrono::steady_clock::time_point endt{};
    uint32_t frames = 0;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSet searchSet = VK_NULL_HANDLE, warpSet = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkPipeline tiledPipe = VK_NULL_HANDLE, warpPipe = VK_NULL_HANDLE;

    const VkImageUsageFlags frameUse = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!makeImg(fullW, fullH, VK_FORMAT_R16G16B16A16_SFLOAT, frameUse, &prevImg, &prevMem, &prevView)) { out = "prev image failed"; goto cleanup; }
    if (!makeImg(fullW, fullH, VK_FORMAT_R16G16B16A16_SFLOAT, frameUse, &curImg, &curMem, &curView)) { out = "cur image failed"; goto cleanup; }
    if (!makeImg(fullW, fullH, VK_FORMAT_R16G16B16A16_SFLOAT, frameUse, &outImg, &outMem, &outView)) { out = "out image failed"; goto cleanup; }
    if (!makeImg(fullW/4, fullH/4, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &fieldImg, &fieldMem, &fieldView)) { out = "field image failed"; goto cleanup; }
    if (!makeImg(1, 1, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &dummyImg, &dummyMem, &dummyView)) { out = "dummy image failed"; goto cleanup; }

    {
        VkDescriptorSetLayoutBinding binds[5]{};
        for (int i = 0; i < 5; i++) {
            binds[i].binding = (uint32_t)i;
            binds[i].descriptorType = (i == 2) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            binds[i].descriptorCount = 1;
            binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo slci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        slci.bindingCount = 5; slci.pBindings = binds;
        if (vkCreateDescriptorSetLayout(dev, &slci, nullptr, &layout) != VK_SUCCESS) { out = "layout failed"; goto cleanup; }
    }

    {
        VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8}};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.maxSets = 2; dpci.poolSizeCount = 2; dpci.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(dev, &dpci, nullptr, &descPool) != VK_SUCCESS) { out = "desc pool failed"; goto cleanup; }
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = descPool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &layout;
        if (vkAllocateDescriptorSets(dev, &dsai, &searchSet) != VK_SUCCESS) { out = "search set failed"; goto cleanup; }
        if (vkAllocateDescriptorSets(dev, &dsai, &warpSet) != VK_SUCCESS) { out = "warp set failed"; goto cleanup; }
    }

    {
        VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plci.setLayoutCount = 1; plci.pSetLayouts = &layout;
        plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &range;
        if (vkCreatePipelineLayout(dev, &plci, nullptr, &pipeLayout) != VK_SUCCESS) { out = "pipe layout failed"; goto cleanup; }
    }
    {
        auto makePipe = [&](const unsigned* spv, unsigned bytes, VkPipeline* p) {
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = bytes; smci.pCode = spv;
            VkShaderModule module = VK_NULL_HANDLE;
            if (vkCreateShaderModule(dev, &smci, nullptr, &module) != VK_SUCCESS) return false;
            VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            cpci.stage.module = module;
            cpci.stage.pName = "main";
            cpci.layout = pipeLayout;
            VkResult rr = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, nullptr, p);
            vkDestroyShaderModule(dev, module, nullptr);
            return rr == VK_SUCCESS;
        };
        if (!makePipe(kTiledSpv, kTiledSpvSize, &tiledPipe)) { out = "tiled pipeline failed"; goto cleanup; }
        if (!makePipe(kWarpSpv, kWarpSpvSize, &warpPipe)) { out = "warp pipeline failed"; goto cleanup; }
    }

    {
        VkDescriptorImageInfo sInfo[5] = {
            {sampler, prevView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {sampler, curView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {nullptr, fieldView, VK_IMAGE_LAYOUT_GENERAL},
            {sampler, dummyView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {sampler, dummyView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        };
        VkDescriptorImageInfo wInfo[5] = {
            {sampler, prevView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {sampler, curView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {nullptr, outView, VK_IMAGE_LAYOUT_GENERAL},
            {sampler, dummyView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {sampler, fieldView, VK_IMAGE_LAYOUT_GENERAL},
        };
        VkWriteDescriptorSet writes[10]{};
        for (int i = 0; i < 5; i++) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = searchSet;
            writes[i].dstBinding = (uint32_t)i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = (i == 2) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &sInfo[i];
            writes[5+i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[5+i].dstSet = warpSet;
            writes[5+i].dstBinding = (uint32_t)i;
            writes[5+i].descriptorCount = 1;
            writes[5+i].descriptorType = (i == 2) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[5+i].pImageInfo = &wInfo[i];
        }
        vkUpdateDescriptorSets(dev, 10, writes, 0, nullptr);
    }

    {
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb, &bi);
        VkImage imgs[] = {prevImg, curImg, dummyImg};
        for (VkImage im : imgs) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = 0; b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = im; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        }
        for (VkImage im : {outImg, fieldImg}) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = 0; b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = im; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        }
        VkClearColorValue zero{}; zero.float32[3] = 1.0f;
        VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, prevImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
        vkCmdClearColorImage(cb, curImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
        vkCmdClearColorImage(cb, dummyImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
        for (VkImage im : imgs) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = im; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        }
        vkEndCommandBuffer(cb);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
        vkQueueSubmit(queue, 1, &si, fence);
        vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX);
        vkResetFences(dev, 1, &fence);
    }

    dur = seconds > 0 ? seconds : 5;
    endt = std::chrono::steady_clock::now() + std::chrono::seconds(dur);
    frames = 0;
    while (std::chrono::steady_clock::now() < endt) {
        uint32_t idx = 0;
        r = vkAcquireNextImageKHR(dev, swap, UINT64_MAX, imgSem, VK_NULL_HANDLE, &idx);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { out = "acquire failed " + std::to_string((int)r); break; }

        vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX);
        vkResetFences(dev, 1, &fence);
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb, &bi);

        // update synthetic prev/cur
        {
            for (VkImage im : {prevImg, curImg}) {
                VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = im; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            }
            float phase = (float)(frames % 60) / 60.0f;
            VkClearColorValue c1{}; c1.float32[0] = 0.2f + 0.6f*phase; c1.float32[1] = 0.3f; c1.float32[2] = 0.7f; c1.float32[3] = 1.0f;
            VkClearColorValue c2{}; c2.float32[0] = 0.8f - 0.6f*phase; c2.float32[1] = 0.6f; c2.float32[2] = 0.2f; c2.float32[3] = 1.0f;
            VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cb, prevImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c1, 1, &all);
            vkCmdClearColorImage(cb, curImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c2, 1, &all);
            for (VkImage im : {prevImg, curImg}) {
                VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = im; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            }
        }

        // search pass (one level r1)
        {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, tiledPipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout, 0, 1, &searchSet, 0, nullptr);
            Push push{(float)fullW, (float)fullH, (float)(fullW/4), (float)(fullH/4), 0.5f, 1, 0, 1};
            vkCmdPushConstants(cb, pipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            vkCmdDispatch(cb, (uint32_t)((fullW/4 + 7)/8), (uint32_t)((fullH/4 + 7)/8), 1);
        }
        // barrier
        {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        }
        // warp pass
        {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, warpPipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout, 0, 1, &warpSet, 0, nullptr);
            Push push{(float)fullW, (float)fullH, (float)(fullW/4), (float)(fullH/4), 0.5f, 0, 0, 1};
            vkCmdPushConstants(cb, pipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
            vkCmdDispatch(cb, (uint32_t)((fullW + 7)/8), (uint32_t)((fullH + 7)/8), 1);
        }
        // barrier
        {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        }
        // out -> transfer src
        {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_GENERAL; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = outImg; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        }
        // swapchain -> transfer dst
        {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = 0; b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = images[idx]; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        }
        // blit
        {
            VkImageBlit blit{};
            blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            blit.srcSubresource.mipLevel = 0;
            blit.srcSubresource.baseArrayLayer = 0;
            blit.srcSubresource.layerCount = 1;
            blit.srcOffsets[0] = {0, 0, 0};
            blit.srcOffsets[1] = {fullW, fullH, 1};
            blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            blit.dstSubresource.mipLevel = 0;
            blit.dstSubresource.baseArrayLayer = 0;
            blit.dstSubresource.layerCount = 1;
            blit.dstOffsets[0] = {0, 0, 0};
            blit.dstOffsets[1] = {(int32_t)extent.width, (int32_t)extent.height, 1};
            vkCmdBlitImage(cb, outImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        }
        // swapchain -> present
        {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = 0;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = images[idx]; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        }
        // out -> general
        {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = outImg; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        }

        vkEndCommandBuffer(cb);

        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &imgSem;
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        si.pWaitDstStageMask = &waitStage;
        si.commandBufferCount = 1; si.pCommandBuffers = &cb;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &renSem;
        r = vkQueueSubmit(queue, 1, &si, fence);
        if (r != VK_SUCCESS) { out = "submit failed " + std::to_string((int)r); break; }

        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &renSem;
        pi.swapchainCount = 1; pi.pSwapchains = &swap; pi.pImageIndices = &idx;
        r = vkQueuePresentKHR(queue, &pi);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { if (out.empty()) out = "present failed " + std::to_string((int)r); break; }

        frames++;
    }

    vkDeviceWaitIdle(dev);
    if (out.empty()) out = "present loop ok: " + std::to_string(fullW) + "x" + std::to_string(fullH) + ", " + std::to_string(frames) + " frames in " + std::to_string(dur) + "s";

cleanup:
    if (tiledPipe) vkDestroyPipeline(dev, tiledPipe, nullptr);
    if (warpPipe) vkDestroyPipeline(dev, warpPipe, nullptr);
    if (pipeLayout) vkDestroyPipelineLayout(dev, pipeLayout, nullptr);
    if (descPool) vkDestroyDescriptorPool(dev, descPool, nullptr);
    if (layout) vkDestroyDescriptorSetLayout(dev, layout, nullptr);
    if (sampler) vkDestroySampler(dev, sampler, nullptr);
    auto destroyImg = [&](VkImage img, VkDeviceMemory mem, VkImageView view) {
        if (view) vkDestroyImageView(dev, view, nullptr);
        if (img) vkDestroyImage(dev, img, nullptr);
        if (mem) vkFreeMemory(dev, mem, nullptr);
    };
    destroyImg(prevImg, prevMem, prevView);
    destroyImg(curImg, curMem, curView);
    destroyImg(outImg, outMem, outView);
    destroyImg(fieldImg, fieldMem, fieldView);
    destroyImg(dummyImg, dummyMem, dummyView);

    vkDestroyFence(dev, fence, nullptr);
    vkDestroySemaphore(dev, renSem, nullptr);
    vkDestroySemaphore(dev, imgSem, nullptr);
    vkDestroyCommandPool(dev, pool, nullptr);
    vkDestroySwapchainKHR(dev, swap, nullptr);
    vkDestroySurfaceKHR(instance, surfaceK, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(instance, nullptr);
    ANativeWindow_release(window);
    return env->NewStringUTF(out.c_str());
}

// ------------------------------------------------------------------ M4 present (capture frames) v61
extern "C" JNIEXPORT jstring JNICALL
Java_dev_framegen_probe_GpuBridge_nativeOverlayPresentCapture(JNIEnv* env, jclass, jobject surface, jint seconds) {
    std::string out;
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    if (!window) return env->NewStringUTF("ANativeWindow_fromSurface failed");
    int w = ANativeWindow_getWidth(window);
    int h = ANativeWindow_getHeight(window);
    if (w <= 0 || h <= 0) { w = 720; h = 1600; }

    jclass probeRunnerCls = env->FindClass("dev/framegen/probe/ProbeRunner");
    if (!probeRunnerCls) { ANativeWindow_release(window); return env->NewStringUTF("ProbeRunner class not found"); }
    jmethodID captureOneMid = env->GetStaticMethodID(probeRunnerCls, "captureOne", "()Landroid/hardware/HardwareBuffer;");
    if (!captureOneMid) { ANativeWindow_release(window); return env->NewStringUTF("captureOne method not found"); }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "FrameGenPresentCapture";
    app.applicationVersion = 61;
    app.apiVersion = VK_API_VERSION_1_1;
    const char* instExts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instExts;
    VkInstance instance = VK_NULL_HANDLE;
    VkResult r = vkCreateInstance(&ici, nullptr, &instance);
    if (r != VK_SUCCESS) { ANativeWindow_release(window); return env->NewStringUTF((std::string("vkCreateInstance failed ") + std::to_string((int)r)).c_str()); }

    uint32_t pc = 0;
    vkEnumeratePhysicalDevices(instance, &pc, nullptr);
    if (pc == 0) { vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF("no physical device"); }
    std::vector<VkPhysicalDevice> devs(pc);
    vkEnumeratePhysicalDevices(instance, &pc, devs.data());

    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t qfi = 0;
    for (uint32_t d = 0; d < pc && phys == VK_NULL_HANDLE; d++) {
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &qn, qs.data());
        for (uint32_t q = 0; q < qn; q++) {
            if (qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                uint32_t extCount = 0;
                vkEnumerateDeviceExtensionProperties(devs[d], nullptr, &extCount, nullptr);
                std::vector<VkExtensionProperties> exts(extCount);
                vkEnumerateDeviceExtensionProperties(devs[d], nullptr, &extCount, exts.data());
                bool hasSwap = false;
                for (auto& e : exts) if (std::string(e.extensionName) == VK_KHR_SWAPCHAIN_EXTENSION_NAME) hasSwap = true;
                if (hasSwap) { phys = devs[d]; qfi = q; break; }
            }
        }
    }
    if (phys == VK_NULL_HANDLE) { vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF("no device with swapchain"); }

    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> exts(extCount);
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, exts.data());
    bool hasAhb = false;
    for (auto& e : exts) if (std::string(e.extensionName) == VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME) hasAhb = true;
    if (!hasAhb) { vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF("no AHB import extension"); }

    const char* devExts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME};
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qfi; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 2; dci.ppEnabledExtensionNames = devExts;
    VkDevice dev = VK_NULL_HANDLE;
    r = vkCreateDevice(phys, &dci, nullptr, &dev);
    if (r != VK_SUCCESS) { vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF((std::string("vkCreateDevice failed ") + std::to_string((int)r)).c_str()); }
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, qfi, 0, &queue);

    PFN_vkGetAndroidHardwareBufferPropertiesANDROID getAhbProps =
        (PFN_vkGetAndroidHardwareBufferPropertiesANDROID) vkGetDeviceProcAddr(dev, "vkGetAndroidHardwareBufferPropertiesANDROID");
    if (!getAhbProps) { vkDestroyDevice(dev, nullptr); vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF("getAhbProps missing"); }

    VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    sci.window = window;
    VkSurfaceKHR surfaceK = VK_NULL_HANDLE;
    auto vkCreateAndroidSurfaceKHR = (PFN_vkCreateAndroidSurfaceKHR) vkGetInstanceProcAddr(instance, "vkCreateAndroidSurfaceKHR");
    r = vkCreateAndroidSurfaceKHR(instance, &sci, nullptr, &surfaceK);
    if (r != VK_SUCCESS) { vkDestroyDevice(dev, nullptr); vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF((std::string("vkCreateAndroidSurfaceKHR failed ") + std::to_string((int)r)).c_str()); }

    uint32_t fc = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surfaceK, &fc, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fc);
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surfaceK, &fc, formats.data());
    VkSurfaceFormatKHR fmt = formats.empty() ? VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR} : formats[0];
    for (auto& f : formats) if (f.format == VK_FORMAT_B8G8R8A8_UNORM) { fmt = f; break; }

    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surfaceK, &caps);
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFF) { extent.width = (uint32_t)w; extent.height = (uint32_t)h; }
    if (extent.width == 0) extent.width = 720;
    if (extent.height == 0) extent.height = 1600;

    uint32_t pmc = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surfaceK, &pmc, nullptr);
    std::vector<VkPresentModeKHR> pms(pmc);
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surfaceK, &pmc, pms.data());
    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
    for (auto m : pms) if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) { pm = m; break; }

    VkSwapchainCreateInfoKHR swci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    swci.surface = surfaceK;
    swci.minImageCount = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && swci.minImageCount > caps.maxImageCount) swci.minImageCount = caps.maxImageCount;
    swci.imageFormat = fmt.format;
    swci.imageColorSpace = fmt.colorSpace;
    swci.imageExtent = extent;
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = caps.currentTransform;
    swci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
        swci.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    swci.presentMode = pm;
    swci.clipped = VK_TRUE;
    VkSwapchainKHR swap = VK_NULL_HANDLE;
    r = vkCreateSwapchainKHR(dev, &swci, nullptr, &swap);
    if (r != VK_SUCCESS) { vkDestroySurfaceKHR(instance, surfaceK, nullptr); vkDestroyDevice(dev, nullptr); vkDestroyInstance(instance, nullptr); ANativeWindow_release(window); return env->NewStringUTF((std::string("vkCreateSwapchainKHR failed ") + std::to_string((int)r)).c_str()); }

    uint32_t imgCount = 0;
    vkGetSwapchainImagesKHR(dev, swap, &imgCount, nullptr);
    std::vector<VkImage> images(imgCount);
    vkGetSwapchainImagesKHR(dev, swap, &imgCount, images.data());

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = qfi;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(dev, &cpci, nullptr, &pool);
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(dev, &cbai, &cb);

    VkSemaphoreCreateInfo sci2{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore imgSem = VK_NULL_HANDLE, renSem = VK_NULL_HANDLE;
    vkCreateSemaphore(dev, &sci2, nullptr, &imgSem);
    vkCreateSemaphore(dev, &sci2, nullptr, &renSem);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VkFence fence = VK_NULL_HANDLE;
    vkCreateFence(dev, &fci, nullptr, &fence);

    struct TmpRes { VkImage img; VkDeviceMemory mem; VkImageView view; };
    std::vector<TmpRes> tmps;
    auto destroyTmps = [&]() {
        for (auto& t : tmps) {
            if (t.view) vkDestroyImageView(dev, t.view, nullptr);
            if (t.img) vkDestroyImage(dev, t.img, nullptr);
            if (t.mem) vkFreeMemory(dev, t.mem, nullptr);
        }
        tmps.clear();
    };

    auto importBlit = [&](jobject hbObj, VkImage target, uint32_t targetW, uint32_t targetH) -> bool {
        AHardwareBuffer* buf = AHardwareBuffer_fromHardwareBuffer(env, hbObj);
        if (!buf) return false;
        VkAndroidHardwareBufferFormatPropertiesANDROID fp{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
        VkAndroidHardwareBufferPropertiesANDROID p{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
        p.pNext = &fp;
        VkResult rr = getAhbProps(dev, buf, &p);
        if (rr != VK_SUCCESS) { AHardwareBuffer_release(buf); return false; }
        if (fp.format == VK_FORMAT_UNDEFINED) { AHardwareBuffer_release(buf); return false; }
        AHardwareBuffer_Desc d{};
        AHardwareBuffer_describe(buf, &d);

        VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.pNext = &ext;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fp.format;
        ci.extent = {d.width, d.height, 1};
        ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage tmpImg = VK_NULL_HANDLE;
        rr = vkCreateImage(dev, &ci, nullptr, &tmpImg);
        if (rr != VK_SUCCESS) { AHardwareBuffer_release(buf); return false; }

        VkImportAndroidHardwareBufferInfoANDROID importInfo{VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
        importInfo.buffer = buf;
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.image = tmpImg;
        ded.pNext = &importInfo;
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(phys, &mp);
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(dev, tmpImg, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.pNext = &ded;
        ai.allocationSize = p.allocationSize;
        ai.memoryTypeIndex = memoryType(mp, req.memoryTypeBits & p.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkDeviceMemory tmpMem = VK_NULL_HANDLE;
        rr = vkAllocateMemory(dev, &ai, nullptr, &tmpMem);
        if (rr != VK_SUCCESS) { vkDestroyImage(dev, tmpImg, nullptr); AHardwareBuffer_release(buf); return false; }
        rr = vkBindImageMemory(dev, tmpImg, tmpMem, 0);
        if (rr != VK_SUCCESS) { vkFreeMemory(dev, tmpMem, nullptr); vkDestroyImage(dev, tmpImg, nullptr); AHardwareBuffer_release(buf); return false; }
        VkImageView tmpView = VK_NULL_HANDLE;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = tmpImg; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fp.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        rr = vkCreateImageView(dev, &vi, nullptr, &tmpView);
        if (rr != VK_SUCCESS) { vkFreeMemory(dev, tmpMem, nullptr); vkDestroyImage(dev, tmpImg, nullptr); AHardwareBuffer_release(buf); return false; }

        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = 0; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = tmpImg; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);

        VkImageBlit blit{};
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.mipLevel = 0;
        blit.srcSubresource.baseArrayLayer = 0;
        blit.srcSubresource.layerCount = 1;
        blit.srcOffsets[0] = {0, 0, 0};
        blit.srcOffsets[1] = {(int32_t)d.width, (int32_t)d.height, 1};
        blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.dstSubresource.mipLevel = 0;
        blit.dstSubresource.baseArrayLayer = 0;
        blit.dstSubresource.layerCount = 1;
        blit.dstOffsets[0] = {0, 0, 0};
        blit.dstOffsets[1] = {(int32_t)targetW, (int32_t)targetH, 1};
        vkCmdBlitImage(cb, tmpImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

        tmps.push_back({tmpImg, tmpMem, tmpView});
        AHardwareBuffer_release(buf);
        return true;
    };

    int dur = seconds > 0 ? seconds : 5;
    auto endt = std::chrono::steady_clock::now() + std::chrono::seconds(dur);
    uint32_t frames = 0;
    while (std::chrono::steady_clock::now() < endt) {
        jobject hbObj = env->CallStaticObjectMethod(probeRunnerCls, captureOneMid);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            if (out.empty()) out = "capture failed";
            break;
        }
        if (!hbObj) {
            if (out.empty()) out = "capture returned null";
            break;
        }

        uint32_t idx = 0;
        r = vkAcquireNextImageKHR(dev, swap, UINT64_MAX, imgSem, VK_NULL_HANDLE, &idx);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            env->DeleteLocalRef(hbObj);
            if (out.empty()) out = "acquire failed " + std::to_string((int)r);
            break;
        }

        vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX);
        vkResetFences(dev, 1, &fence);
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb, &bi);

        VkImageMemoryBarrier b0{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b0.srcAccessMask = 0;
        b0.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b0.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b0.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b0.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b0.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b0.image = images[idx];
        b0.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b0);

        if (!importBlit(hbObj, images[idx], extent.width, extent.height)) {
            env->DeleteLocalRef(hbObj);
            if (out.empty()) out = "import failed";
            break;
        }

        VkImageMemoryBarrier b1{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b1.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b1.dstAccessMask = 0;
        b1.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b1.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.image = images[idx];
        b1.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b1);

        vkEndCommandBuffer(cb);

        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &imgSem;
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        si.pWaitDstStageMask = &waitStage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &renSem;
        r = vkQueueSubmit(queue, 1, &si, fence);
        if (r != VK_SUCCESS) {
            env->DeleteLocalRef(hbObj);
            if (out.empty()) out = "submit failed " + std::to_string((int)r);
            break;
        }

        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &renSem;
        pi.swapchainCount = 1;
        pi.pSwapchains = &swap;
        pi.pImageIndices = &idx;
        r = vkQueuePresentKHR(queue, &pi);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            env->DeleteLocalRef(hbObj);
            if (out.empty()) out = "present failed " + std::to_string((int)r);
            break;
        }

        vkDeviceWaitIdle(dev);
        destroyTmps();
        env->DeleteLocalRef(hbObj);
        frames++;
    }

    vkDeviceWaitIdle(dev);
    destroyTmps();

    if (out.empty()) out = "capture present ok: " + std::to_string(extent.width) + "x" + std::to_string(extent.height) + ", " + std::to_string(frames) + " frames in " + std::to_string(dur) + "s";

    vkDestroyFence(dev, fence, nullptr);
    vkDestroySemaphore(dev, renSem, nullptr);
    vkDestroySemaphore(dev, imgSem, nullptr);
    vkDestroyCommandPool(dev, pool, nullptr);
    vkDestroySwapchainKHR(dev, swap, nullptr);
    vkDestroySurfaceKHR(instance, surfaceK, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(instance, nullptr);
    ANativeWindow_release(window);
    return env->NewStringUTF(out.c_str());
}
