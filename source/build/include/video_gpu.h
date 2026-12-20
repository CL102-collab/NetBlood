#pragma once

#include <string>

struct VideoGpu
{
    std::string id;
    std::string name;
};

// The launcher offers Automatic followed by physical devices when there is a choice.
int videoGetGpuCount(int renderer);
char const *videoGetGpuName(int renderer, int index);
int videoGetGpuIndex(int renderer);
void videoSetGpuIndex(int renderer, int index);

// Persist the device identifier across changes in enumeration order. Empty means Automatic.
char const *videoGetGpuPreference(int renderer);
void videoSetGpuPreference(int renderer, char const *id);
