#include "framegen_vk.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <vector>

namespace fg = hos::framegen;
using Byte = uint8_t;
using Pixels = std::vector<Byte>;

static constexpr int w = 173, h = 115, margin = 3, bars = 5;
static constexpr int sw = w + 2*margin, sh = h + 2*margin, ow = w + 2*bars;
static constexpr VkFormat format = VK_FORMAT_R8G8B8A8_SRGB;
static constexpr VkImageSubresourceLayers layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
static constexpr VkDeviceSize upload_bytes = sw*sh*4, read_bytes = ow*h*4;

void check(VkResult r, const char* operation) {
    if (r == VK_SUCCESS) return;
    std::cerr << "FAIL " << operation << " | Vulkan result " << r << " | expected VK_SUCCESS\n";
    std::exit(1);
}

void require(bool ok, const char* test, double observed, const char* expected) {
    std::cout << (ok ? "PASS " : "FAIL ") << test << " | observed " << observed << " | expected " << expected << '\n';
    if (!ok) std::exit(1);
}

struct Fixture {
    struct Image { VkImage image; VkDeviceMemory memory; };
    struct Buffer { VkBuffer buffer; VkDeviceMemory memory; Byte* data; };
    VkInstance instance{};
    VkDevice device{};
    VkQueue queue{};
    VkCommandPool pool{};
    VkCommandBuffer cmd{};
    VkPhysicalDeviceMemoryProperties memory{};
    Image source{}, target{};
    Buffer upload{}, read{};
    fg::Resources resources;
    bool source_initial = true;

    bool init() {
        VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        ai.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &ai;
        if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
        uint32_t count = 0;
        if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS || !count) return false;
        std::vector<VkPhysicalDevice> devices(count);
        check(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "enumerate devices");
        uint32_t family = 0;
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        for (auto candidate : devices) {
            VkPhysicalDeviceProperties properties;
            vkGetPhysicalDeviceProperties(candidate, &properties);
            if (properties.apiVersion < VK_API_VERSION_1_3) continue;
            VkPhysicalDeviceVulkan13Features f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
            VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            query.pNext = &f;
            vkGetPhysicalDeviceFeatures2(candidate, &query);
            if (!f.synchronization2 || !f.maintenance4) continue;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, nullptr);
            std::vector<VkQueueFamilyProperties> q(count);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, q.data());
            for (uint32_t i = 0; i < count; ++i) {
                if ((q[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT|VK_QUEUE_COMPUTE_BIT)) !=
                    (VK_QUEUE_GRAPHICS_BIT|VK_QUEUE_COMPUTE_BIT)) continue;
                family = i;
                pd = candidate;
                break;
            }
            if (pd) break;
        }
        if (!pd) return false;
        float priority = 1;
        VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qi.queueFamilyIndex = family;
        qi.queueCount = 1;
        qi.pQueuePriorities = &priority;
        VkPhysicalDeviceVulkan13Features features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        features.synchronization2 = features.maintenance4 = VK_TRUE;
        VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        di.pNext = &features;
        di.queueCreateInfoCount = 1;
        di.pQueueCreateInfos = &qi;
        check(vkCreateDevice(pd, &di, nullptr, &device), "device");
        vkGetDeviceQueue(device, family, 0, &queue);
        vkGetPhysicalDeviceMemoryProperties(pd, &memory);
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = family;
        check(vkCreateCommandPool(device, &pi, nullptr, &pool), "command pool");
        VkCommandBufferAllocateInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ci.commandPool = pool;
        ci.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(device, &ci, &cmd), "command buffer");
        source = image(sw, sh);
        target = image(ow, h);
        upload = buffer(upload_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        read = buffer(read_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        check(resources.init(device, vkGetDeviceProcAddr, memory, {w,h}, fg::max_outputs), "framegen setup");
        return true;
    }

    VkDeviceMemory allocate(const VkMemoryRequirements& req, VkMemoryPropertyFlags flags) {
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            if (!(req.memoryTypeBits & (1u<<i)) || (memory.memoryTypes[i].propertyFlags & flags) != flags) continue;
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = req.size;
            ai.memoryTypeIndex = i;
            VkDeviceMemory m{};
            check(vkAllocateMemory(device, &ai, nullptr, &m), "fixture allocation");
            return m;
        }
        std::cerr << "Missing Vulkan memory type for test fixture\n";
        std::exit(2);
    }

    Image image(uint32_t width, uint32_t height) {
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = format;
        ci.extent = {width,height,1};
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        Image im{};
        check(vkCreateImage(device, &ci, nullptr, &im.image), "fixture image");
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, im.image, &req);
        im.memory = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(vkBindImageMemory(device, im.image, im.memory, 0), "bind image");
        return im;
    }

    Buffer buffer(VkDeviceSize size, VkBufferUsageFlags usage) {
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        ci.size = size;
        ci.usage = usage;
        Buffer b{};
        check(vkCreateBuffer(device, &ci, nullptr, &b.buffer), "fixture buffer");
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, b.buffer, &req);
        b.memory = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check(vkBindBufferMemory(device, b.buffer, b.memory, 0), "bind buffer");
        void* data = nullptr;
        check(vkMapMemory(device, b.memory, 0, size, 0, &data), "map buffer");
        b.data = static_cast<Byte*>(data);
        return b;
    }

    void begin() {
        check(vkResetCommandPool(device, pool, 0), "reset command pool");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(cmd, &bi), "begin recording");
    }

    void finish() {
        check(vkEndCommandBuffer(cmd), "end recording");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        check(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE), "submit");
        check(vkQueueWaitIdle(queue), "finish");
    }

    void general(VkImage image, bool discard, bool host_read = false) {
        VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        if (host_read) {
            b.dstStageMask |= VK_PIPELINE_STAGE_2_HOST_BIT;
            b.dstAccessMask |= VK_ACCESS_2_HOST_READ_BIT;
        }
        VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        ib.srcStageMask = ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        ib.srcAccessMask = ib.dstAccessMask = b.srcAccessMask;
        ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = image;
        ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &b;
        di.imageMemoryBarrierCount = discard ? 1 : 0;
        di.pImageMemoryBarriers = &ib;
        vkCmdPipelineBarrier2(cmd, &di);
    }

    void frame(const Pixels& pixels, int slot, const fg::Schedule& schedule, bool continuous) {
        std::memcpy(upload.data, pixels.data(), upload_bytes);
        const int32_t crop[] = {margin,margin,w,h};
        begin();
        general(source.image, source_initial);
        source_initial = false;
        const VkBufferImageCopy copy{0,0,0,layers,{}, {sw,sh,1}};
        vkCmdCopyBufferToImage(cmd, upload.buffer, source.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        resources.record(cmd,source.image,fg::source_rect(sw,sh,crop,true),slot,schedule,continuous,false);
        finish();
    }

    Pixels capture(VkImage im, bool direct = false) {
        begin();
        general(target.image, true);
        const VkClearColorValue black{{0,0,0,1}};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        vkCmdClearColorImage(cmd,target.image,VK_IMAGE_LAYOUT_GENERAL,&black,1,&range);
        general(target.image, false);
        const auto box = fg::letterbox(w,h,ow,h);
        const VkImageBlit blit{layers, {{direct ? margin : 0, direct ? margin+h : 0,0},
                                       {direct ? margin+w : w, direct ? margin : h,1}},
                               layers, {{box.x,box.y,0},{box.x+box.w,box.y+box.h,1}}};
        vkCmdBlitImage(cmd,im,VK_IMAGE_LAYOUT_GENERAL,target.image,VK_IMAGE_LAYOUT_GENERAL,1,&blit,VK_FILTER_NEAREST);
        general(target.image, false);
        const VkBufferImageCopy copy{0,0,0,layers,{}, {ow,h,1}};
        vkCmdCopyImageToBuffer(cmd,target.image,VK_IMAGE_LAYOUT_GENERAL,read.buffer,1,&copy);
        general(target.image, false, true);
        finish();
        return {read.data, read.data+read_bytes};
    }

    ~Fixture() {
        if (device) {
            resources.reset();
            for (auto b : {upload, read}) {
                vkUnmapMemory(device,b.memory);
                vkDestroyBuffer(device,b.buffer,nullptr);
                vkFreeMemory(device,b.memory,nullptr);
            }
            for (auto im : {source,target}) {
                vkDestroyImage(device,im.image,nullptr);
                vkFreeMemory(device,im.memory,nullptr);
            }
            vkDestroyCommandPool(device,pool,nullptr);
            vkDestroyDevice(device,nullptr);
        }
        if (instance) vkDestroyInstance(instance,nullptr);
    }
};

Byte value(int x, int y, double motion) {
    const double sx = x - motion;
    if (sx < 24 || sx >= 136 || y < 16 || y >= 96) return 32;
    // Motif irrégulier mais stable dans les blocs de luminance 4×4.
    const unsigned col = unsigned(sx) / 4, row = unsigned(y) / 4;
    return Byte(126 + ((col*19 + row*23 + col*row*37) % 119));
}

Pixels picture(int dx, int kind = 0) {
    Pixels pixels(upload_bytes, 255);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int loc = ((margin+h-1-y)*sw + x+margin)*4;
            const Byte v = kind == 1 ? Byte(24 + 100*x/w + 100*y/h) : kind == 2 ? 240 : value(x,y,dx);
            for (int c = 0; c < 3; ++c) pixels[loc+c] = v;
        }
    return pixels;
}

double linear(Byte v) {
    const double f = v/255.0;
    return f <= .04045 ? f/12.92 : std::pow((f+.055)/1.055,2.4);
}

void translation(Fixture& f, int slot, const fg::Schedule& schedule) {
    const auto a = picture(0), b = picture(8);
    fg::Schedule prime;
    prime.add(1, 0);
    f.frame(a, (slot+1)%3, prime, false);
    f.frame(b, slot, schedule, true);
    require(!f.resources.cut(slot), "translation cut flag", f.resources.cut(slot), "0");
    for (int i = 0; i < schedule.count && !schedule.outputs[i].real(); ++i) {
        const double t = schedule.outputs[i].t;
        const auto generated = f.capture(f.resources.output(slot,i,false));
        double errors[4]{};
        double center = 0;
        unsigned area = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const double actual = linear(generated[(y*ow+x+bars)*4]);
                // L'interpolation des couleurs de la référence est linéaire.
                const double point = x - 8*t;
                const int left = int(std::floor(point));
                const double weight = point-left;
                const double expected = (1-weight)*linear(value(left,y,0)) + weight*linear(value(left+1,y,0));
                const double v0 = linear(value(x,y,0)), v1 = linear(value(x,y,8));
                const double distances[] = {expected,v0,v1,(1-t)*v0+t*v1};
                for (int k = 0; k < 4; ++k) errors[k] += std::pow(actual-distances[k],2);
                if (actual > linear(100)) ++area, center += x;
            }
        require(area && std::abs(center / area - (79.5 + 8*t)) <= 1,
                "patch displacement error in pixels", area ? center/area - (79.5+8*t) : -1, "between -1 and 1");
        require(area >= 112*80*.94 && area <= 112*80*1.06, "sharp patch area", area, "within 6% of one patch");
        const double ratio = errors[0] / std::min({errors[1],errors[2],errors[3]});
        require(ratio < 1, "error vs endpoints and crossfade", ratio, "<1");
    }
}

int main() {
    Fixture f;
    if (!f.init()) {
        std::cerr << "Missing prerequisite | Vulkan 1.3 compute device or software driver\n";
        return 2;
    }
    for (int n = 2; n <= 4; ++n) {
        fg::Timing t;
        t.next(n,1000000000,16666667,120,false);
        translation(f,0,t.next(n,1016666667,16666667,120,true));
    }
    fg::Timing auto_timing;
    auto_timing.next(1,1000000000,16666667,144,false);
    translation(f,0,auto_timing.next(1,1016666667,16666667,144,true));

    fg::Schedule prime, midpoint;
    prime.add(1,0);
    midpoint.add(.5,0);
    midpoint.add(1,1);
    const auto ramp = picture(0,1);
    f.frame(ramp,0,prime,false);
    f.frame(ramp,1,midpoint,true);
    const auto real = f.capture(f.resources.output(1,1,true));
    const auto direct = f.capture(f.source.image,true);
    const auto generated = f.capture(f.resources.output(1,0,false));
    int peak_real = 0, peak_generated = 0;
    for (size_t i = 0; i < real.size(); ++i) {
        peak_real = std::max(peak_real,std::abs(int(real[i])-int(direct[i])));
        peak_generated = std::max(peak_generated,std::abs(int(generated[i])-int(direct[i])));
    }
    require(std::abs(int(direct[bars*4])-24) <= 1 && direct[0] == 0 && direct[(h-1)*ow*4+bars*4] > 110,
            "expected flipped crop and black letterbox", direct[bars*4], "24 at the top of the ramp");
    require(peak_real <= 1, "real end crop, flip, bars and sRGB ramp", peak_real, "<=1 code value");
    require(peak_generated <= 1, "identical frame crop, flip, bars and sRGB ramp", peak_generated, "<=1 code value");

    f.frame(picture(0,2),2,midpoint,true);
    require(f.resources.cut(2), "hard cut", f.resources.cut(2), "1");
}
