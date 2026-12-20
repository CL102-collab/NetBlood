#include "video_gpu.h"
#include "renderer_types.h"

#include <map>
#include <vector>

#ifdef USE_VULKAN
# include "vulkan_renderer.h"
#endif
#ifdef USE_METAL
# include "metal_renderer.h"
#endif

namespace {

std::string vulkanPreference, metalPreference;

std::string *gpuPreference(int renderer)
{
    switch (renderer)
    {
        case REND_VULKAN: return &vulkanPreference;
        case REND_METAL: return &metalPreference;
        default: return nullptr;
    }
}

#if defined(USE_VULKAN) || defined(USE_METAL)
std::vector<VideoGpu> distinguishMatchingNames(std::vector<VideoGpu> devices)
{
    std::map<std::string, int> names;
    std::map<std::string, int> occurrences;
    for (auto const &device : devices)
        ++names[device.name];

    for (auto &device : devices)
        if (names[device.name] > 1)
            device.name += " (" + std::to_string(++occurrences[device.name]) + ")";

    return devices;
}
#endif

std::vector<VideoGpu> const &availableGpus(int renderer)
{
    switch (renderer)
    {
#ifdef USE_VULKAN
        case REND_VULKAN:
        {
            static auto const devices = distinguishMatchingNames(vulkanEnumerateGpus());
            return devices;
        }
#endif
#ifdef USE_METAL
        case REND_METAL:
        {
            static auto const devices = distinguishMatchingNames(metalEnumerateGpus());
            return devices;
        }
#endif
        default:
        {
            static std::vector<VideoGpu> const devices;
            return devices;
        }
    }
}

} // namespace

int videoGetGpuCount(int renderer)
{
    auto const count = availableGpus(renderer).size();
    return count > 1 ? static_cast<int>(count) + 1 : 0;
}

char const *videoGetGpuName(int renderer, int index)
{
    if (index < 0 || index >= videoGetGpuCount(renderer))
        return nullptr;

    return index == 0 ? "Automatic (high performance)" : availableGpus(renderer)[index - 1].name.c_str();
}

int videoGetGpuIndex(int renderer)
{
    auto const *preference = gpuPreference(renderer);
    if (!preference || preference->empty())
        return 0;

    auto const &devices = availableGpus(renderer);
    for (int index = 1, count = videoGetGpuCount(renderer); index < count; ++index)
        if (devices[index - 1].id == *preference)
            return index;

    return 0;
}

void videoSetGpuIndex(int renderer, int index)
{
    if (index < 0 || index >= videoGetGpuCount(renderer))
        return;

    videoSetGpuPreference(renderer, index == 0 ? "" : availableGpus(renderer)[index - 1].id.c_str());
}

char const *videoGetGpuPreference(int renderer)
{
    auto const *preference = gpuPreference(renderer);
    return preference ? preference->c_str() : "";
}

void videoSetGpuPreference(int renderer, char const *id)
{
    if (auto *preference = gpuPreference(renderer))
        *preference = id ? id : "";
}
