// Fonctions Vulkan qu'ffx_vk.cpp (SDK FidelityFX 1.1.4) appelle directement, sans passer par vkDeviceProcAddr : sous
// Windows, la DLL d'AMD est liée à vulkan-1.lib. Ici, elles sont prises au premier appel dans le chargeur Vulkan du
// système (libvulkan.so.1, déjà ouvert par le jeu) : la bibliothèque n'a pas besoin de lui à sa construction.
#include <dlfcn.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

namespace {
void* chargeur()
{
    static void* m = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    return m;
}
template <typename F>
F fonction(const char* nom)
{
    void* m = chargeur();
    return m ? reinterpret_cast<F>(dlsym(m, nom)) : nullptr;
}
}  // namespace

#define VISIBLE extern "C" __attribute__((visibility("hidden")))

VISIBLE VKAPI_ATTR VkResult VKAPI_CALL vkCreateBuffer(VkDevice d, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* a,
                                                     VkBuffer* b)
{
    static auto f = fonction<PFN_vkCreateBuffer>("vkCreateBuffer");
    return f ? f(d, ci, a, b) : VK_ERROR_INITIALIZATION_FAILED;
}
VISIBLE VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties2(VkPhysicalDevice p, VkPhysicalDeviceProperties2* o)
{
    static auto f = fonction<PFN_vkGetPhysicalDeviceProperties2>("vkGetPhysicalDeviceProperties2");
    if (f) f(p, o);
}
VISIBLE VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures2(VkPhysicalDevice p, VkPhysicalDeviceFeatures2* o)
{
    static auto f = fonction<PFN_vkGetPhysicalDeviceFeatures2>("vkGetPhysicalDeviceFeatures2");
    if (f) f(p, o);
}
VISIBLE VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures(VkPhysicalDevice p, VkPhysicalDeviceFeatures* o)
{
    static auto f = fonction<PFN_vkGetPhysicalDeviceFeatures>("vkGetPhysicalDeviceFeatures");
    if (f) f(p, o);
}
VISIBLE VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties(VkPhysicalDevice p, VkPhysicalDeviceProperties* o)
{
    static auto f = fonction<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties");
    if (f) f(p, o);
}
VISIBLE VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties* o)
{
    static auto f = fonction<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties");
    if (f) f(p, o);
}
VISIBLE VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(VkPhysicalDevice p, const char* couche, uint32_t* n,
                                                                           VkExtensionProperties* o)
{
    static auto f = fonction<PFN_vkEnumerateDeviceExtensionProperties>("vkEnumerateDeviceExtensionProperties");
    return f ? f(p, couche, n, o) : VK_ERROR_INITIALIZATION_FAILED;
}
VISIBLE VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice d, const char* nom)
{
    static auto f = fonction<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
    return f ? f(d, nom) : nullptr;
}

// Génération d'images du FSR 3 (chaîne de présentation d'AMD, non construite ici) : seule la mise à l'échelle sert
#include <FidelityFX/host/backends/vk/ffx_vk.h>
FfxErrorCode ffxSetFrameGenerationConfigToSwapchainVK(FfxFrameGenerationConfig const*)
{
    return FFX_ERROR_INVALID_ARGUMENT;
}
