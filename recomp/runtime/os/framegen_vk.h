#pragma once

#include "framegen_timing.h"
#include <vulkan/vulkan.h>

namespace hos::framegen {

inline constexpr VkFormat color_format = VK_FORMAT_R16G16B16A16_SFLOAT;

struct Rect {
    int32_t x, y, w, h;
    bool flip;
    bool operator==(const Rect& b) const {
        return x == b.x && y == b.y && w == b.w && h == b.h && flip == b.flip;
    }
};

inline Rect source_rect(uint32_t w, uint32_t h, const int32_t* crop, bool flip) {
    if (!crop || crop[2] <= 0 || crop[3] <= 0) return {0, 0, int32_t(w), int32_t(h), flip};
    const int x = std::clamp(crop[0], 0, int32_t(w));
    const int y = std::clamp(crop[1], 0, int32_t(h));
    return {x, y, std::min(crop[2], int32_t(w) - x), std::min(crop[3], int32_t(h) - y), flip};
}

inline Rect letterbox(int w, int h, int window_w, int window_h) {
    int dw = window_w, dh = window_h;
    if (int64_t(window_w) * h > int64_t(window_h) * w) dw = int(int64_t(window_h) * w / h);
    else dh = int(int64_t(window_w) * h / w);
    return {(window_w - dw) / 2, (window_h - dh) / 2, dw, dh, false};
}

// À utiliser sur la même file Vulkan que les lectures des résultats. Attendre
// les soumissions qui utilisent un ensemble avant de le réutiliser ou détruire.
class Resources {
public:
    VkResult init(VkDevice device, PFN_vkGetDeviceProcAddr load,
                  const VkPhysicalDeviceMemoryProperties& memory, VkExtent2D extent, int generated_capacity);
    void reset();
    void record(VkCommandBuffer cmd, VkImage source, const Rect& region, int slot, const Schedule& schedule,
                bool continuous, bool camera_cut);
    VkImage output(int slot, int index, bool real) const {
        return real ? slots_[slot].real.image : slots_[slot].generated[index].image;
    }
    bool cut(int slot) const { return *slots_[slot].cut != 0; }
    VkExtent2D extent() const { return extent_; }

private:
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };
    struct Slot {
        Image real, generated[max_outputs];
        VkBuffer scene = VK_NULL_HANDLE;
        VkDeviceMemory scene_memory = VK_NULL_HANDLE;
        uint32_t* cut = nullptr;
        VkDescriptorSet sets[4 + max_outputs]{};
    };
    struct Parameters { float t = 0; uint32_t reset = 0; };
    enum Pass { Luma, Cut, Flow, Median, Synth, PassCount };

    VkResult create(int capacity);
    VkResult make_image(Image& image, VkExtent2D extent);
    void drop(Image& image);
    void to_general(VkCommandBuffer cmd, VkImage image, bool discard);
    void barrier(VkCommandBuffer cmd);
    void dispatch(VkCommandBuffer cmd, Pass pass, VkDescriptorSet set, const Image* a, const Image* b,
                  const Image* c, const Image* dst, VkBuffer scene, VkExtent2D groups, Parameters params);
    uint32_t memory_type(uint32_t mask, VkMemoryPropertyFlags flags) const;

    VkDevice device_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory_{};
    VkExtent2D extent_{}, luma_extent_{}, flow_extent_{};
    VkDescriptorSetLayout descriptors_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkPipeline pipelines_[PassCount]{};
    Image color_[2], luma_[2], flow_[2];
    Slot slots_[pair_slots];
    int next_ = 0;

#define RECOMP_FRAMEGEN_DEVICE_FUNCTIONS(X) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkAllocateMemory) X(vkFreeMemory) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreateComputePipelines) X(vkDestroyPipeline) \
    X(vkCreateSampler) X(vkDestroySampler) X(vkCmdPipelineBarrier2) X(vkCmdBlitImage) X(vkCmdCopyImage) \
    X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch)
#define RECOMP_FRAMEGEN_DECLARE(name) PFN_##name name = nullptr;
    RECOMP_FRAMEGEN_DEVICE_FUNCTIONS(RECOMP_FRAMEGEN_DECLARE)
#undef RECOMP_FRAMEGEN_DECLARE
};

}  // namespace hos::framegen
