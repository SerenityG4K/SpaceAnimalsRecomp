#include "framegen_vk.h"
#include "framegen_spirv.h"

namespace hos::framegen {
namespace {

constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

VkExtent2D divide(VkExtent2D e, uint32_t divisor) {
    return {(e.width + divisor - 1) / divisor, (e.height + divisor - 1) / divisor};
}

constexpr VkDescriptorType types[] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};

}  // namespace

uint32_t Resources::memory_type(uint32_t mask, VkMemoryPropertyFlags flags) const {
    for (uint32_t i = 0; i < memory_.memoryTypeCount; ++i)
        if ((mask & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & flags) == flags) return i;
    return UINT32_MAX;
}

VkResult Resources::make_image(Image& image, VkExtent2D extent) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = color_format;
    ci.extent = {extent.width, extent.height, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = usage;
    auto r = vkCreateImage(device_, &ci, nullptr, &image.image);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device_, image.image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) return VK_ERROR_FEATURE_NOT_PRESENT;
    r = vkAllocateMemory(device_, &ai, nullptr, &image.memory);
    if (r != VK_SUCCESS) return r;
    r = vkBindImageMemory(device_, image.image, image.memory, 0);
    if (r != VK_SUCCESS) return r;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = color_format;
    vi.subresourceRange = range;
    return vkCreateImageView(device_, &vi, nullptr, &image.view);
}

void Resources::drop(Image& i) {
    if (i.view) vkDestroyImageView(device_, i.view, nullptr);
    if (i.image) vkDestroyImage(device_, i.image, nullptr);
    if (i.memory) vkFreeMemory(device_, i.memory, nullptr);
}

VkResult Resources::init(VkDevice device, PFN_vkGetDeviceProcAddr load,
                         const VkPhysicalDeviceMemoryProperties& memory, VkExtent2D extent, int capacity) {
    reset();
    if (!extent.width || !extent.height || capacity < 1 || capacity > max_outputs)
        return VK_ERROR_INITIALIZATION_FAILED;
#define RECOMP_FRAMEGEN_LOAD(name) \
    name = reinterpret_cast<PFN_##name>(load(device, #name)); \
    if (!name) return VK_ERROR_FEATURE_NOT_PRESENT;
    RECOMP_FRAMEGEN_DEVICE_FUNCTIONS(RECOMP_FRAMEGEN_LOAD)
#undef RECOMP_FRAMEGEN_LOAD
    device_ = device;
    memory_ = memory;
    extent_ = extent;
    luma_extent_ = divide(extent, 4);
    flow_extent_ = divide(extent, 16);
    VkResult result = create(capacity);
    if (result != VK_SUCCESS) reset();
    return result;
}

VkResult Resources::create(int capacity) {
    VkDescriptorSetLayoutBinding bindings[5]{};
    for (uint32_t i = 0; i < 5; ++i)
        bindings[i] = {i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dci.bindingCount = 5;
    dci.pBindings = bindings;
    auto r = vkCreateDescriptorSetLayout(device_, &dci, nullptr, &descriptors_);
    if (r != VK_SUCCESS) return r;
    VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Parameters)};
    VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    lci.setLayoutCount = 1;
    lci.pSetLayouts = &descriptors_;
    lci.pushConstantRangeCount = 1;
    lci.pPushConstantRanges = &push;
    r = vkCreatePipelineLayout(device_, &lci, nullptr, &layout_);
    if (r != VK_SUCCESS) return r;
    struct Shader { const uint32_t* code; size_t bytes; };
    const Shader shaders[] = {{FRAMEGEN_LUMA_SPV, sizeof FRAMEGEN_LUMA_SPV},
                             {FRAMEGEN_CUT_SPV, sizeof FRAMEGEN_CUT_SPV},
                             {FRAMEGEN_FLOW_SPV, sizeof FRAMEGEN_FLOW_SPV},
                             {FRAMEGEN_MEDIAN_SPV, sizeof FRAMEGEN_MEDIAN_SPV},
                             {FRAMEGEN_SYNTH_SPV, sizeof FRAMEGEN_SYNTH_SPV}};
    for (int i = 0; i < PassCount; ++i) {
        VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        sm.codeSize = shaders[i].bytes;
        sm.pCode = shaders[i].code;
        VkShaderModule module = VK_NULL_HANDLE;
        r = vkCreateShaderModule(device_, &sm, nullptr, &module);
        if (r != VK_SUCCESS) return r;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                    VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
        ci.layout = layout_;
        r = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &ci, nullptr, &pipelines_[i]);
        vkDestroyShaderModule(device_, module, nullptr);
        if (r != VK_SUCCESS) return r;
    }
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    r = vkCreateSampler(device_, &sci, nullptr, &sampler_);
    if (r != VK_SUCCESS) return r;

    const auto sets = uint32_t(4 + capacity);
    const uint32_t total = sets * pair_slots;
    const VkDescriptorPoolSize sizes[] = {{types[0], 3*total}, {types[3], total}, {types[4], total}};
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = total;
    pci.poolSizeCount = 3;
    pci.pPoolSizes = sizes;
    r = vkCreateDescriptorPool(device_, &pci, nullptr, &pool_);
    if (r != VK_SUCCESS) return r;
    VkDescriptorSetLayout layouts[4 + max_outputs];
    std::fill(std::begin(layouts), std::end(layouts), descriptors_);
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = pool_;
    dai.descriptorSetCount = sets;
    dai.pSetLayouts = layouts;
    for (auto& slot : slots_) {
        r = vkAllocateDescriptorSets(device_, &dai, slot.sets);
        if (r != VK_SUCCESS) return r;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = sizeof(uint32_t);
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        r = vkCreateBuffer(device_, &bi, nullptr, &slot.scene);
        if (r != VK_SUCCESS) return r;
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device_, slot.scene, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memory_type(req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX) return VK_ERROR_FEATURE_NOT_PRESENT;
        r = vkAllocateMemory(device_, &ai, nullptr, &slot.scene_memory);
        if (r != VK_SUCCESS) return r;
        r = vkBindBufferMemory(device_, slot.scene, slot.scene_memory, 0);
        if (r != VK_SUCCESS) return r;
        void* ptr = nullptr;
        r = vkMapMemory(device_, slot.scene_memory, 0, sizeof(uint32_t), 0, &ptr);
        if (r != VK_SUCCESS) return r;
        slot.cut = static_cast<uint32_t*>(ptr);
        r = make_image(slot.real, extent_);
        if (r != VK_SUCCESS) return r;
        for (int i = 0; i < capacity; ++i) {
            r = make_image(slot.generated[i], extent_);
            if (r != VK_SUCCESS) return r;
        }
    }
    for (int i = 0; i < 2; ++i) {
        r = make_image(color_[i], extent_);
        if (r != VK_SUCCESS) return r;
        r = make_image(luma_[i], luma_extent_);
        if (r != VK_SUCCESS) return r;
        r = make_image(flow_[i], flow_extent_);
        if (r != VK_SUCCESS) return r;
    }
    return VK_SUCCESS;
}

void Resources::reset() {
    if (!device_) return;
    if (pool_) vkDestroyDescriptorPool(device_, pool_, nullptr);
    for (auto& slot : slots_) {
        if (slot.cut) vkUnmapMemory(device_, slot.scene_memory);
        if (slot.scene) vkDestroyBuffer(device_, slot.scene, nullptr);
        if (slot.scene_memory) vkFreeMemory(device_, slot.scene_memory, nullptr);
        drop(slot.real);
        for (auto& i : slot.generated) drop(i);
    }
    for (int i = 0; i < 2; ++i) {
        drop(color_[i]);
        drop(luma_[i]);
        drop(flow_[i]);
    }
    if (sampler_) vkDestroySampler(device_, sampler_, nullptr);
    for (auto p : pipelines_)
        if (p) vkDestroyPipeline(device_, p, nullptr);
    if (layout_) vkDestroyPipelineLayout(device_, layout_, nullptr);
    if (descriptors_) vkDestroyDescriptorSetLayout(device_, descriptors_, nullptr);
    *this = {};
}

void Resources::to_general(VkCommandBuffer cmd, VkImage image, bool discard) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = discard ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = range;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
}

void Resources::barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstStageMask |= VK_PIPELINE_STAGE_2_HOST_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
}

void Resources::dispatch(VkCommandBuffer cmd, Pass pass, VkDescriptorSet set, const Image* a, const Image* b,
                         const Image* c, const Image* dst, VkBuffer scene, VkExtent2D groups, Parameters params) {
    const Image* const images[] = {a, b, c, dst};
    VkDescriptorImageInfo info[4]{};
    VkWriteDescriptorSet writes[5]{};
    VkDescriptorBufferInfo bi{scene, 0, sizeof(uint32_t)};
    uint32_t n = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        if (!images[i]) continue;
        info[i] = {i == 3 ? VK_NULL_HANDLE : sampler_, images[i]->view, VK_IMAGE_LAYOUT_GENERAL};
        writes[n++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, types[i], &info[i], nullptr, nullptr};
    }
    if (scene)
        writes[n++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 4, 0, 1, types[4], nullptr, &bi, nullptr};
    vkUpdateDescriptorSets(device_, n, writes, 0, nullptr);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines_[pass]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof params, &params);
    vkCmdDispatch(cmd, groups.width, groups.height, 1);
}

void Resources::record(VkCommandBuffer cmd, VkImage source, const Rect& crop, int index, const Schedule& schedule,
                       bool continuous, bool camera_cut) {
    Slot& slot = slots_[index];
    const int current = next_, previous = current ^ 1;
    next_ ^= 1;
    const auto& color = color_[current];
    to_general(cmd, color.image, true);
    to_general(cmd, source, false);
    const VkImageSubresourceLayers layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    const int32_t y0 = crop.y, y1 = y0 + crop.h;
    const VkImageBlit blit{layers, {{crop.x, crop.flip ? y1 : y0, 0}, {crop.x + crop.w, crop.flip ? y0 : y1, 1}},
                          layers, {{0,0,0}, {crop.w,crop.h,1}}};
    vkCmdBlitImage(cmd, source, VK_IMAGE_LAYOUT_GENERAL, color.image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_NEAREST);
    barrier(cmd);

    to_general(cmd, slot.real.image, true);
    const VkImageCopy copy{layers, {}, layers, {}, {extent_.width, extent_.height, 1}};
    vkCmdCopyImage(cmd, color.image, VK_IMAGE_LAYOUT_GENERAL, slot.real.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    to_general(cmd, luma_[current].image, true);
    dispatch(cmd, Luma, slot.sets[0], &color, nullptr, nullptr, &luma_[current], VK_NULL_HANDLE, divide(luma_extent_, 8), {});
    barrier(cmd);

    const int generated = schedule.count && schedule.outputs[schedule.count - 1].real() ? schedule.count - 1 : schedule.count;
    if (!continuous || !generated) return;
    dispatch(cmd, Cut, slot.sets[1], &luma_[previous], &luma_[current], nullptr, nullptr, slot.scene, {1,1},
             {0, uint32_t(camera_cut)});
    barrier(cmd);
    to_general(cmd, flow_[0].image, true);
    dispatch(cmd, Flow, slot.sets[2], &luma_[previous], &luma_[current], nullptr, &flow_[0], slot.scene,
             divide(flow_extent_, 8), {});
    barrier(cmd);
    to_general(cmd, flow_[1].image, true);
    dispatch(cmd, Median, slot.sets[3], &flow_[0], nullptr, nullptr, &flow_[1], slot.scene, divide(flow_extent_, 8), {});
    barrier(cmd);
    for (int i = 0; i < generated; ++i) {
        to_general(cmd, slot.generated[i].image, true);
        dispatch(cmd, Synth, slot.sets[4 + i], &color_[previous], &color, &flow_[1], &slot.generated[i], slot.scene,
                 divide(extent_, 8), {float(schedule.outputs[i].t), 0});
    }
    barrier(cmd);
}

}  // namespace hos::framegen
