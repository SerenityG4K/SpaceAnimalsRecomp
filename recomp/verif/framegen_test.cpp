#include "framegen_vk.h"
#include "settings.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <set>
#include <string>

namespace fg = hos::framegen;
namespace hos {
void logf(const char*, const char*, ...) {}
}

void expect(bool ok, const char* name, const std::string& observed, const char* expected) {
    std::cout << (ok ? "PASS " : "FAIL ") << name << " | observed " << observed << " | expected " << expected << '\n';
    if (!ok) std::exit(1);
}

void queue_test() {
    fg::Pair slots[fg::pair_slots];
    std::deque<int> waiting;
    for (int i = 0; i < fg::pair_slots; ++i) {
        const int index = fg::reserve_pair(slots, 0);
        expect(index == i, "reserve output pair", std::to_string(index), "next free pair");
        waiting.push_back(index);
        slots[index].producer = i + 1;
        slots[index].pending = true;
    }
    slots[0].schedule.add(.5, 1000000);
    slots[0].schedule.add(1, 5000000);
    slots[1].schedule.add(1, 20000000);
    slots[2].schedule.add(1, 40000000);
    expect(fg::expired(slots[0].schedule.outputs[0], 10000000, slots, waiting, 2) &&
           !fg::expired(slots[0].schedule.outputs[1], 10000000, slots, waiting, 2),
           "late synthetic and real outputs", "synthetic expired, real preserved", "real preserved until a newer real is due");
    expect(fg::expired(slots[0].schedule.outputs[1], 21000000, slots, waiting, 2) &&
           !fg::expired(slots[0].schedule.outputs[1], 21000000, slots, waiting, 1),
           "superseded real output", "expired only with the newer real ready", "GPU completion and deadline checked");
    slots[0].retired = 4;
    int index = fg::reserve_pair(slots, 0);
    expect(index < 0 && waiting.size() == fg::pair_slots,
           "overloaded queue", std::to_string(waiting.size()) + " queued jobs, direct presentation requested",
           "no queued job evicted until the display switches to its direct path");
    while (!waiting.empty()) fg::release_front(slots, waiting);
    index = fg::reserve_pair(slots, 2);
    expect(index == 1, "resume after overload", std::to_string(index), "pair 1, pair 0 still being read");
    index = fg::reserve_pair(slots, 4);
    expect(index == 0, "retire the previous display copy", std::to_string(index), "pair 0");
}

void queue_pressure_test() {
    constexpr int64_t period = 16666667, start = 1000000000;
    fg::Timing timing;
    fg::Pair slots[fg::pair_slots];
    std::deque<int> waiting{0, 1, 2};
    for (int i : waiting) slots[i].pending = true;
    // Le worker extrait la dernière copie à 1 ms. Le GPU la termine à 2 ms.
    int64_t now = start;
    auto clock = [&] { return now; };
    auto advance = [&](int64_t at) {
        now = at;
        if (slots[0].pending && at >= start + 1000000) {
            slots[0].retired = 4;
            fg::release_front(slots, waiting);
        }
        return true;
    };
    const auto reserve = [&] { return fg::reserve_pair(slots, now >= start + 2000000 ? 4 : 3); };
    timing.next(2, start - period, period, 120, false);
    const int recovered = fg::wait_for_pair(period, clock, advance, reserve);
    const auto job = timing.next(2, now, period, 120, true);
    expect(recovered == 0 && now == start + 2000000 && waiting == std::deque<int>{1, 2} &&
               job.count == 2 && job.outputs[0].t == 0.5 && job.outputs[1].real(),
           "2x with a temporarily full ring", "retired copy reused at 2 ms, two pending pairs preserved",
           "one generated midpoint and one real endpoint without clearing the display queue");

    for (const int hz : {30, 60, 240}) {
        now = start;
        const int64_t p = 1000000000 / hz;
        auto wake = [&](int64_t at) { now = at; return true; };
        const int result = fg::wait_for_pair(p, clock, wake, [] { return -1; });
        expect(result < 0 && now - start == std::min<int64_t>(4000000, p / 4),
               "persistent ring pressure", std::to_string(now - start) + " ns until direct fallback",
               "at most one quarter of a game period, capped at 4 ms");
    }
    int probes = 0;
    const auto cancelled = fg::wait_for_pair(period, clock, [](int64_t) { return false; }, [&] { return ++probes; });
    expect(cancelled < 0 && probes == 0, "display stopped during ring wait", "wait cancelled",
           "no further access to GPU state");

    fg::GenerationBackoff backoff;
    const bool first = backoff.overloaded(start, period);
    const auto later = start + 10 * period;
    const bool isolated = backoff.overloaded(later, period);
    const auto repeated = later + 2 * period;
    expect(!first && !isolated && !backoff.direct(later + period),
           "isolated full rings", "next input eligible for generation", "no 100 ms pause");
    expect(backoff.overloaded(repeated, period) && backoff.direct(repeated + 99999999) &&
               !backoff.direct(repeated + 100000000),
           "repeated full rings", "100 ms on direct presentation", "bounded fallback during sustained overload");
}

void present_rate_test() {
    constexpr int64_t second = 1000000000;
    fg::PresentRate rate;
    fg::Timing timing;
    const auto run = [&](int64_t start, int hz, bool generated, bool rebase) {
        fg::PresentSample sample;
        for (int i = 1; i <= hz; ++i) {
            const int64_t now = start + i * second / hz;
            if (rebase && i % 3 == 0) timing.reset();
            auto s = rate.note(!generated || i % 2 == 0, now);
            if (s.seconds) sample = s;
        }
        return sample;
    };
    rate.note(true, second);
    expect(rate.fps(second) == 0, "first presentation sample", "pending", "no FPS until measured");
    const auto doubled = run(second, 120, true, false);
    expect(doubled.fps() == 120 && doubled.shown[0] == 60 && doubled.shown[1] == 60,
           "120 present FPS", std::to_string(doubled.fps()), "120 with 60 real, 60 generated");
    const auto fallback = run(2*second, 60, false, true);
    expect(fallback.fps() == 60 && fallback.shown[0] == 60 && rate.fps(3*second) == 60,
           "real fallback survives repeated scheduling resets", std::to_string(fallback.fps()), "60, without zeros");
    const auto resumed = run(3*second, 120, true, true);
    expect(resumed.fps() == 120 && rate.fps(4*second) == 120,
           "rate recovers after saturation", std::to_string(resumed.fps()), "120");
    expect(rate.fps(5*second) == 0, "no recent presentation", "unavailable", "previous rate expires after one second");
}

void timing_test() {
    constexpr int64_t start = 1000000000, period = 16666667;
    fg::Timing direct;
    auto real_only = direct.next(0, start, period, 120, false);
    expect(real_only.count == 1 && real_only.outputs[0].real() && real_only.outputs[0].due == start,
           "Off", std::to_string(real_only.count), "1 immediate real frame");
    for (int mode = 2; mode <= 4; ++mode) {
        fg::Timing scheduler;
        int real = 0, generated = 0;
        int64_t prev = 0;
        bool order = true;
        for (int frame = 0; frame < 4; ++frame) {
            auto batch = scheduler.next(mode, start + frame * period, period, 240, frame != 0);
            for (int i = 0; i < batch.count; ++i) {
                const auto output = batch.outputs[i];
                real += output.real();
                generated += !output.real();
                if (frame)
                    order &= std::abs(output.t - double(i+1)/mode) < 1e-8 &&
                             std::abs(output.due - prev - period/mode) <= 3;
                prev = output.due;
            }
        }
        expect(real == 4 && generated == 3*(mode-1) && order, fg::modes[mode],
               std::to_string(real) + " real and " + std::to_string(generated) + " generated",
               "4 real and 3/6/9 generated with uniform fractions and deadlines");
        expect(scheduler.next(mode, start + 300000000, period, 120, true).count == 1,
               "stall and monitor change", "1 output", "1 real output");
        const auto reset = scheduler.next(mode, start + 310000000, period, 120, false);
        expect(reset.count == 1 && reset.outputs[0].real(), "discontinuous source", std::to_string(reset.count), "1 real output");
    }
    struct Case { int fps, hz, output; bool jitter; };
    for (const auto c : {Case{60,60,60,true}, {45,60,60,false}, {60,144,144,false},
                         {75,60,60,false}, {30,240,120,false}, {60,0,60,false}}) {
        fg::Timing scheduler;
        int real = 0, total = 0;
        int64_t last = 0;
        bool deadlines = true;
        for (int i = 0; i <= c.fps; ++i) {
            const auto at = start + (i*1000000000ll + c.fps/2)/c.fps
                          + (c.jitter ? (i%2 == 0 ? 1000000 : -1000000) : 0);
            const auto b = scheduler.next(1, at, 1000000000ll/c.fps, c.hz, i != 0);
            for (int k = 0; k < b.count; ++k) {
                deadlines &= last < b.outputs[k].due;
                last = b.outputs[k].due;
                if (i == 0) continue;
                ++total;
                real += b.outputs[k].real();
            }
        }
        const std::string title = "Auto " + std::to_string(c.fps) + " FPS at " + std::to_string(c.hz) + " Hz";
        const int expected_real = std::min(c.fps, c.hz ? c.hz : 60);
        expect(deadlines && std::abs(total-c.output) <= 1 && std::abs(real-expected_real) <= (c.hz < c.fps && c.hz ? 1 : 0),
               title.c_str(), std::to_string(total) + " outputs, " + std::to_string(real) + " real",
               (std::to_string(c.output) + " outputs within one slot, " + std::to_string(expected_real) + " real").c_str());
    }
    fg::Timing scheduler;
    int64_t last = 0, now = start;
    struct Change { int hz, fps, requested; };
    for (const auto c : {Change{144,60,144}, {60,60,60}, {60,45,60}, {0,45,60}}) {
        const int64_t step = 1000000000ll / c.fps;
        int count = 0;
        bool increasing = true;
        for (int i = 0; i <= c.fps; ++i) {
            now += step;
            const auto batch = scheduler.next(1, now, step, c.hz, true);
            for (int j = 0; j < batch.count; ++j) {
                increasing &= batch.outputs[j].due > last;
                last = batch.outputs[j].due;
            }
            if (i) count += batch.count;
        }
        expect(increasing && std::abs(count-c.requested) <= 1, "Auto rate/monitor change",
               std::to_string(count), ("increasing deadlines and " + std::to_string(c.requested) + " outputs").c_str());
    }
}

void display_capacity_test() {
    expect(fg::copy_lead(2, 60, 119.88) == 8333333 && fg::copy_lead(4, 60, 119.88) == 4166667 &&
               fg::copy_lead(1, 60, 144) == 6944444 && fg::copy_lead(2, 30, 60) == 8333333,
           "display copy preparation", "one target interval, capped at 8.33 ms",
           "time to acquire and copy while keeping the scheduled presentation deadline");
    const auto off = fg::window_image_count(2, 0, false);
    const auto ready = fg::window_image_count(2, 0, true);
    const auto limited = fg::window_image_count(2, 2, true);
    expect(off == 2 && ready == 3 && limited == 2 && fg::window_image_count(4, 8, true) == 4,
           "swapchain image count", std::to_string(off) + ", " + std::to_string(ready) + ", " + std::to_string(limited),
           "Off uses 2, framegen uses 3 within surface limits");

    const auto spare = fg::window_image_count(2, 0, true, true);
    const auto capped = fg::window_image_count(2, 3, true, true);
    expect(spare == 4 && capped == 3 && fg::window_image_count(2, 0, false, true) == 2,
           "optional fourth swapchain image", std::to_string(spare) + ", " + std::to_string(capped),
           "4 when supported, 3 when capped, 2 with framegen Off");

    constexpr int64_t period = 16666667;
    const int64_t start = 1000000000;
    bool bounded = true;
    for (int mode : {1,2,3,4}) {
        fg::Timing timing;
        int64_t previous = 0;
        for (int i = 0; i < 60; ++i) {
            const int64_t now = start + i * period;
            // L'invité a planifié plus de deux vblanks d'avance.
            const auto job = timing.next(mode, now, period, 120, i != 0, now + 3*period);
            bounded &= job.count && job.outputs[job.count-1].due <= now + 2*period;
            for (int j = 0; j < job.count; ++j) {
                bounded &= job.outputs[j].due > previous;
                previous = job.outputs[j].due;
            }
        }
    }
    expect(bounded, "virtual vblank queue lookahead", bounded ? "bounded" : "too much lookahead",
           "no queued deadline beyond two base frame intervals");
}

void auto_overload_test() {
    constexpr int64_t start = 1000000000, period = 16666667;
    fg::Timing timing;
    int reals = 0, generated = 0, expired_reals = 0;
    int64_t previous = 0;
    bool order = true;
    fg::Pair queue[fg::pair_slots];
    const std::deque<int> waiting{0};
    for (int frame = 0; frame <= 60; ++frame) {
        // Décalage plus grand que la tolérance du créneau par rapport au vblank.
        const int64_t now = start + frame*period + (frame >= 6 ? 3700000 : 0);
        const auto batch = timing.next(1, now, period, 119.88, frame != 0);
        order &= batch.count && batch.outputs[batch.count-1].real() && batch.outputs[0].due > previous;
        if (!batch.count) continue;
        previous = batch.outputs[batch.count-1].due;
        if (!frame) continue;
        for (int i = 0; i < batch.count; ++i) {
            const auto& out = batch.outputs[i];
            const bool dropped = fg::expired(out, out.due + 6500000, queue, waiting, 0);
            if (out.real()) ++reals, expired_reals += dropped;
            else generated += dropped;
        }
    }
    expect(order && reals == 60 && expired_reals == 0 && generated >= 58 && generated <= 62,
           "Auto on 119.88 Hz after a phase shift and late GPU output",
           std::to_string(reals) + " real outputs, " + std::to_string(generated) + " generated outputs dropped",
           "60 real outputs preserved with bounded synthesis");

    timing.reset();
    bool paced = true;
    previous = 0;
    for (int frame = 0; frame <= 60; ++frame) {
        const int64_t vblank = start + frame*period;
        const int64_t jitter = (frame%2 ? 500000 : 6500000);
        const auto batch = timing.next(1, vblank-jitter, period, 119.88, frame != 0, vblank);
        paced &= batch.count == (frame ? 2 : 1) && batch.outputs[batch.count-1].real();
        for (int i = 0; i < batch.count; ++i) {
            const int64_t due = batch.outputs[i].due;
            if (previous) paced &= std::abs(due-previous-8333333) < 250000;
            previous = due;
        }
    }
    expect(paced, "Auto uses virtual vblank across source jitter", paced ? "even cadence" : "unstable cadence",
           "one generated and one real within 0.25 ms of an 8.33 ms interval");

    fg::GenerationBackoff backoff;
    bool early = false;
    for (int i = 0; i < 3; ++i) early |= backoff.missed(start + i*period);
    backoff.generated();
    for (int i = 3; i < 6; ++i) early |= backoff.missed(start + i*period);
    const auto pause = start + 6*period;
    const bool triggered = backoff.missed(pause);
    expect(!early && triggered && backoff.direct(pause) && backoff.direct(pause+199000000)
               && !backoff.missed(pause+100000000) && !backoff.direct(pause+200000000),
           "Auto overload backoff", "direct during a 200 ms pause, then resume",
           "four consecutive misses trigger a bounded pause");
}

namespace {

int allocations, pipelines;
int fail_image, fail_pipeline;
uintptr_t next_handle = 16;
uint32_t scene = 0;
template<class T> VkResult make(T* out) { *out = reinterpret_cast<T>(++next_handle); return VK_SUCCESS; }
int live = 0;
std::set<uintptr_t> handles;
template<class T> VkResult tracked(T* out) {
    ++live;
    const auto result = make(out);
    handles.insert(reinterpret_cast<uintptr_t>(*out));
    return result;
}
#define CREATE(name, Info, Handle) \
    VkResult VKAPI_CALL name(VkDevice, const Info*, const VkAllocationCallbacks*, Handle* out) { return tracked(out); }
#define DROP(name, Handle) \
    void VKAPI_CALL name(VkDevice, Handle handle, const VkAllocationCallbacks*) { \
        if (--live < 0 || handles.erase(reinterpret_cast<uintptr_t>(handle)) != 1) std::abort(); \
    }

CREATE(shader, VkShaderModuleCreateInfo, VkShaderModule)
CREATE(view, VkImageViewCreateInfo, VkImageView)
CREATE(memory, VkMemoryAllocateInfo, VkDeviceMemory)
CREATE(buffer, VkBufferCreateInfo, VkBuffer)
CREATE(ds_layout, VkDescriptorSetLayoutCreateInfo, VkDescriptorSetLayout)
CREATE(layout, VkPipelineLayoutCreateInfo, VkPipelineLayout)
CREATE(pool, VkDescriptorPoolCreateInfo, VkDescriptorPool)
CREATE(sampler, VkSamplerCreateInfo, VkSampler)
DROP(drop_shader, VkShaderModule)
DROP(drop_view, VkImageView)
DROP(drop_memory, VkDeviceMemory)
DROP(drop_image, VkImage)
DROP(drop_buffer, VkBuffer)
DROP(drop_ds_layout, VkDescriptorSetLayout)
DROP(drop_layout, VkPipelineLayout)
DROP(drop_pool, VkDescriptorPool)
DROP(drop_sampler, VkSampler)
DROP(drop_pipeline, VkPipeline)

VkResult VKAPI_CALL image(VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkImage* out) {
    return ++allocations == fail_image ? VK_ERROR_OUT_OF_DEVICE_MEMORY : tracked(out);
}
VkResult VKAPI_CALL pipeline(VkDevice, VkPipelineCache, uint32_t count, const VkComputePipelineCreateInfo*,
                             const VkAllocationCallbacks*, VkPipeline* out) {
    if (count != 1) std::abort();
    return ++pipelines == fail_pipeline ? VK_ERROR_OUT_OF_HOST_MEMORY : tracked(out);
}
VkResult VKAPI_CALL sets(VkDevice, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* out) {
    for (uint32_t i = 0; i < info->descriptorSetCount; ++i) make(out+i);
    return VK_SUCCESS;
}
void VKAPI_CALL requirements_image(VkDevice, VkImage, VkMemoryRequirements* req) { *req = {4096, 1, 1}; }
void VKAPI_CALL requirements_buffer(VkDevice, VkBuffer, VkMemoryRequirements* req) { *req = {4096, 1, 1}; }
VkResult VKAPI_CALL bind_image(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) { return VK_SUCCESS; }
VkResult VKAPI_CALL bind_buffer(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) { return VK_SUCCESS; }
VkResult VKAPI_CALL map(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void** p) {
    *p = &scene;
    return VK_SUCCESS;
}
void VKAPI_CALL unmap(VkDevice, VkDeviceMemory) {}
void VKAPI_CALL unused() { std::abort(); }

PFN_vkVoidFunction VKAPI_CALL loader(VkDevice, const char* name) {
#define HANDLER(vk, fn) if (std::string_view(name) == #vk) return reinterpret_cast<PFN_vkVoidFunction>(fn);
    HANDLER(vkCreateImage,image) HANDLER(vkDestroyImage,drop_image)
    HANDLER(vkCreateImageView,view) HANDLER(vkDestroyImageView,drop_view)
    HANDLER(vkGetImageMemoryRequirements,requirements_image) HANDLER(vkBindImageMemory,bind_image)
    HANDLER(vkAllocateMemory,memory) HANDLER(vkFreeMemory,drop_memory)
    HANDLER(vkCreateBuffer,buffer) HANDLER(vkDestroyBuffer,drop_buffer)
    HANDLER(vkGetBufferMemoryRequirements,requirements_buffer) HANDLER(vkBindBufferMemory,bind_buffer)
    HANDLER(vkMapMemory,map) HANDLER(vkUnmapMemory,unmap)
    HANDLER(vkCreateDescriptorSetLayout,ds_layout) HANDLER(vkDestroyDescriptorSetLayout,drop_ds_layout)
    HANDLER(vkCreatePipelineLayout,layout) HANDLER(vkDestroyPipelineLayout,drop_layout)
    HANDLER(vkCreateDescriptorPool,pool) HANDLER(vkDestroyDescriptorPool,drop_pool)
    HANDLER(vkAllocateDescriptorSets,sets)
    HANDLER(vkCreateShaderModule,shader) HANDLER(vkDestroyShaderModule,drop_shader)
    HANDLER(vkCreateComputePipelines,pipeline) HANDLER(vkDestroyPipeline,drop_pipeline)
    HANDLER(vkCreateSampler,sampler) HANDLER(vkDestroySampler,drop_sampler)
#undef HANDLER
    if (std::string_view(name).substr(0,5) == "vkCmd" || std::string_view(name) == "vkUpdateDescriptorSets") return unused;
    return nullptr;
}

void resource_test() {
    VkPhysicalDeviceMemoryProperties mem{};
    mem.memoryTypeCount = 1;
    mem.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const auto dev = reinterpret_cast<VkDevice>(1);
    fg::Resources res;
    // Un échec partiel de construction doit libérer exactement les objets déjà créés.
    for (int failure : {1, 3, 5}) {
        fail_pipeline = failure;
        pipelines = 0;
        const auto result = res.init(dev, loader, mem, {8,8}, 4);
        expect(result == VK_ERROR_OUT_OF_HOST_MEMORY && live == 0 && !res.extent().width,
               "pipeline creation failure", std::to_string(live) + " live handles", "0 live handles");
    }
    fail_pipeline = 0;
    fail_image = 2;
    allocations = 0;
    const auto initial = res.init(dev, loader, mem, {8,8}, 4);
    expect(initial == VK_ERROR_OUT_OF_DEVICE_MEMORY && live == 0 && !res.extent().width,
           "partial initial image allocation", std::to_string(live) + " live handles", "0 live handles");
    constexpr int images = fg::pair_slots * (fg::max_outputs + 1) + 6;
    for (int failure : {1, 2, images}) {
        fail_image = 0;
        const auto first = res.init(dev, loader, mem, {8,8}, 4);
        expect(first == VK_SUCCESS && live > 0, "first allocation", std::to_string(live) + " live handles", ">0 live handles");
        fail_image = failure;
        allocations = 0;
        const auto result = res.init(dev, loader, mem, {12,12}, 4);
        expect(result == VK_ERROR_OUT_OF_DEVICE_MEMORY && live == 0 && !res.extent().width,
               "image allocation failure on resize", std::to_string(live) + " live handles", "0 live handles");
    }
    res.reset();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 1) {
        hos::set_frame_pacing(false);
        expect(!hos::frame_pacing_enabled() && !hos::settings().frame_pacing,
               "live frame pacing", "disabled", "runtime reader and settings agree");
        timing_test();
        queue_test();
        queue_pressure_test();
        present_rate_test();
        auto_overload_test();
        display_capacity_test();
        resource_test();
        return 0;
    }
    // Chaque essai charge le fichier dans un nouveau processus, comme le jeu.
    const std::string expected = argv[1];
    if (argc == 4) {
        char* args[] = {argv[0], argv[2], argv[3]};
        hos::settings_init(3, args);
    } else hos::settings_init(1, argv);
    const int mode = hos::settings().frame_generation;
    expect(fg::modes[mode] == expected, "mode config", fg::modes[mode], expected.c_str());
    const std::string original = "; saved configuration\nother = keep\nframe_generation = off\n";
    const auto changed = hos::ini_remplacer(original, hos::settings_lignes(hos::settings()));
    const std::string expected_line = "frame_generation = " + expected + "\n";
    expect(changed.find(expected_line) != std::string::npos && changed.find("other = keep") != std::string::npos,
           "settings writer", expected_line.substr(0, expected_line.size()-1), "selected mode and unrelated key");
}
