// Native Vulkan backend regression checks. No original game data is required.
// SPDX-License-Identifier: GPL-2.0-only
#include "vulkan_renderer.h"
#include <SDL.h>
#include <glad/glad.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#ifdef __linux__
#include <sched.h>
#endif
#ifdef VULKAN_BACKEND_TEST_DISPATCH
#include <atomic>
#include <map>
#include <set>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

static PFN_vkBeginCommandBuffer __real_vkBeginCommandBuffer = nullptr;
static PFN_vkAllocateDescriptorSets __real_vkAllocateDescriptorSets = nullptr;
static PFN_vkQueueSubmit __real_vkQueueSubmit = nullptr;
static PFN_vkResetFences __real_vkResetFences = nullptr;
static PFN_vkWaitForFences __real_vkWaitForFences = nullptr;
static PFN_vkGetFenceStatus __real_vkGetFenceStatus = nullptr;
static PFN_vkQueueWaitIdle __real_vkQueueWaitIdle = nullptr;
static PFN_vkDeviceWaitIdle __real_vkDeviceWaitIdle = nullptr;
static PFN_vkAcquireNextImageKHR __real_vkAcquireNextImageKHR = nullptr;
static PFN_vkQueuePresentKHR __real_vkQueuePresentKHR = nullptr;
static PFN_vkCmdBlitImage __real_vkCmdBlitImage = nullptr;
static PFN_vkCmdClearColorImage __real_vkCmdClearColorImage = nullptr;

namespace {
std::atomic<unsigned> injectedFailure(0);
std::atomic<uint64_t> failureCaller(0);
std::atomic<bool> failureObserved(false);
std::atomic<unsigned> backgroundGateReached(0);
std::atomic<unsigned> backgroundGateHeld(0);
std::atomic<bool> releaseBackgroundGate(false);
std::atomic<unsigned> injectedSubmissionFailure(0);
std::atomic<bool> submissionFailureObserved(false);
char const *missingEntryPoint = nullptr;
std::atomic<unsigned> recordingGateExpected(0), recordingGateArrived(0);
std::atomic<bool> recordingGateTimedOut(false);

struct FenceAudit
{
    bool enabled = false;
    uint64_t submissions = 0, unfencedSubmissions = 0, queueIdles = 0, deviceIdles = 0;
    uint64_t waits = 0, resets = 0, unsafeResets = 0, unsafeSubmissions = 0, notReadyObservations = 0;
    unsigned maxObservedUnsignaled = 0;
    std::set<VkFence> fences;
    std::map<VkFence, bool> submitted;
};
FenceAudit fenceAudit;
VkImageBlit lastPresentBlit = {};
VkFilter lastPresentFilter = VK_FILTER_LINEAR;
VkImage lastPresentDestination = VK_NULL_HANDLE;
VkImage lastClearedColorImage = VK_NULL_HANDLE;
VkClearColorValue lastClearColor = {};

bool injectSubmissionFailure(unsigned kind)
{
    unsigned expected = kind;
    if (!injectedSubmissionFailure.compare_exchange_strong(expected, 0)) return false;
    submissionFailureObserved.store(true);
    return true;
}

bool waitForBackgroundGate(bool waitForRelease)
{
    uint32_t const started = SDL_GetTicks();
    while (waitForRelease ? !releaseBackgroundGate.load() : backgroundGateHeld.load() == 0)
    {
        if (SDL_GetTicks() - started > 5000) return false;
        SDL_Delay(1);
    }
    return true;
}

bool injectWorkerFailure(unsigned kind)
{
    if (static_cast<uint64_t>(SDL_ThreadID()) == failureCaller.load()) return false;
    unsigned expected = kind;
    if (!injectedFailure.compare_exchange_strong(expected, 0)) return false;
    failureObserved.store(true);
    return true;
}
}

// Test-only dispatch wrappers inject real worker error returns. Production
// builds have no injection controls; all other calls reach the driver.
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkBeginCommandBuffer(
    VkCommandBuffer command, VkCommandBufferBeginInfo const *info)
{
    if (info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)
    {
        // Device-level dispatch can record the small CPU-policy test batch in
        // less than a scheduler timeslice. Rendezvous in the actual command
        // recording call so overlap checks do not depend on host timing. A
        // backend that dispatches the workers serially still fails the bound.
        unsigned const expected = recordingGateExpected.load();
        if (expected > 1 && recordingGateArrived.fetch_add(1) < expected)
        {
            uint32_t const start = SDL_GetTicks();
            while (recordingGateArrived.load() < expected)
            {
                if (SDL_GetTicks() - start > 5000)
                {
                    recordingGateTimedOut.store(true);
                    break;
                }
                SDL_Delay(1);
            }
        }
        if (injectedFailure.load() == 3)
        {
            if (static_cast<uint64_t>(SDL_ThreadID()) == failureCaller.load())
            {
                // Do not fail the caller until a background thread has really
                // begun a secondary command buffer and is still recording it.
                bool const backgroundActive = waitForBackgroundGate(false);
                injectedFailure.store(0);
                failureObserved.store(backgroundActive);
                releaseBackgroundGate.store(true);
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            VkResult const result = __real_vkBeginCommandBuffer(command, info);
            if (result == VK_SUCCESS)
            {
                backgroundGateHeld.fetch_add(1);
                backgroundGateReached.fetch_add(1);
                waitForBackgroundGate(true);
                backgroundGateHeld.fetch_sub(1);
            }
            return result;
        }
        if (injectWorkerFailure(1)) return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return __real_vkBeginCommandBuffer(command, info);
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateDescriptorSets(
    VkDevice device, VkDescriptorSetAllocateInfo const *info, VkDescriptorSet *sets)
{
    if (injectWorkerFailure(2)) return VK_ERROR_OUT_OF_HOST_MEMORY;
    return __real_vkAllocateDescriptorSets(device, info, sets);
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueueSubmit(
    VkQueue queue, uint32_t count, VkSubmitInfo const *submits, VkFence fence)
{
    if (injectSubmissionFailure(1)) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkResult const result = __real_vkQueueSubmit(queue, count, submits, fence);
    if (fenceAudit.enabled && result == VK_SUCCESS)
    {
        ++fenceAudit.submissions;
        if (!fence) ++fenceAudit.unfencedSubmissions;
        else
        {
            // A reset removes the prior submission from this map. Submitting
            // the same still-pending fence without reset is a lifetime error.
            if (fenceAudit.submitted[fence]) ++fenceAudit.unsafeSubmissions;
            fenceAudit.submitted[fence] = true;
            fenceAudit.fences.insert(fence);
        }
    }
    return result;
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkResetFences(
    VkDevice device, uint32_t count, VkFence const *fences)
{
    if (fenceAudit.enabled)
    {
        fenceAudit.resets += count;
        for (uint32_t i = 0; i < count; ++i)
            if (fenceAudit.submitted[fences[i]] && __real_vkGetFenceStatus(device, fences[i]) == VK_NOT_READY)
                ++fenceAudit.unsafeResets;
    }
    VkResult const result = __real_vkResetFences(device, count, fences);
    if (fenceAudit.enabled && result == VK_SUCCESS)
        for (uint32_t i = 0; i < count; ++i) fenceAudit.submitted[fences[i]] = false;
    return result;
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkWaitForFences(
    VkDevice device, uint32_t count, VkFence const *fences, VkBool32 all, uint64_t timeout)
{
    if (fenceAudit.enabled) ++fenceAudit.waits;
    return __real_vkWaitForFences(device, count, fences, all, timeout);
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetFenceStatus(VkDevice device, VkFence fence)
{
    VkResult const result = __real_vkGetFenceStatus(device, fence);
    if (fenceAudit.enabled)
    {
        if (result == VK_NOT_READY) ++fenceAudit.notReadyObservations;
        unsigned unsignaled = 0;
        for (auto const &entry : fenceAudit.submitted)
            if (entry.second && __real_vkGetFenceStatus(device, entry.first) == VK_NOT_READY) ++unsignaled;
        if (unsignaled > fenceAudit.maxObservedUnsignaled) fenceAudit.maxObservedUnsignaled = unsignaled;
    }
    return result;
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueueWaitIdle(VkQueue queue)
{
    if (fenceAudit.enabled) ++fenceAudit.queueIdles;
    return __real_vkQueueWaitIdle(queue);
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkDeviceWaitIdle(VkDevice device)
{
    if (fenceAudit.enabled) ++fenceAudit.deviceIdles;
    if (injectSubmissionFailure(5)) return VK_ERROR_OUT_OF_HOST_MEMORY;
    return __real_vkDeviceWaitIdle(device);
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAcquireNextImageKHR(
    VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t *index)
{
    if (injectSubmissionFailure(2)) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (injectSubmissionFailure(3)) return VK_ERROR_OUT_OF_DATE_KHR;
    return __real_vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, index);
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueuePresentKHR(VkQueue queue, VkPresentInfoKHR const *info)
{
    VkResult const result = __real_vkQueuePresentKHR(queue, info);
    if ((result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) && injectSubmissionFailure(4))
        return VK_SUBOPTIMAL_KHR;
    return result;
}

extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdBlitImage(VkCommandBuffer command, VkImage src, VkImageLayout srcLayout,
                                                          VkImage dst, VkImageLayout dstLayout, uint32_t count,
                                                          VkImageBlit const *regions, VkFilter filter)
{
    lastPresentBlit = regions[0];
    lastPresentFilter = filter;
    lastPresentDestination = dst;
    __real_vkCmdBlitImage(command, src, srcLayout, dst, dstLayout, count, regions, filter);
}

extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdClearColorImage(VkCommandBuffer command, VkImage image, VkImageLayout layout,
                                                                VkClearColorValue const *color, uint32_t count,
                                                                VkImageSubresourceRange const *ranges)
{
    lastClearedColorImage = image;
    lastClearColor = *color;
    __real_vkCmdClearColorImage(command, image, layout, color, count, ranges);
}

// Used only by the test build's dispatcher; the executable never links Vulkan.
// Retain the actual driver function for each existing failure/fence wrapper.
PFN_vkVoidFunction vulkanTestResolveProc(char const *name, PFN_vkVoidFunction address)
{
    if (missingEntryPoint && std::strcmp(name, missingEntryPoint) == 0) return nullptr;
#define WRAP_PROC(command) \
    if (std::strcmp(name, #command) == 0) { \
        __real_##command = reinterpret_cast<PFN_##command>(address); \
        return address ? reinterpret_cast<PFN_vkVoidFunction>(__wrap_##command) : nullptr; \
    }
    WRAP_PROC(vkBeginCommandBuffer)
    WRAP_PROC(vkAllocateDescriptorSets)
    WRAP_PROC(vkQueueSubmit)
    WRAP_PROC(vkResetFences)
    WRAP_PROC(vkWaitForFences)
    WRAP_PROC(vkGetFenceStatus)
    WRAP_PROC(vkQueueWaitIdle)
    WRAP_PROC(vkDeviceWaitIdle)
    WRAP_PROC(vkAcquireNextImageKHR)
    WRAP_PROC(vkQueuePresentKHR)
    WRAP_PROC(vkCmdBlitImage)
    WRAP_PROC(vkCmdClearColorImage)
#undef WRAP_PROC
    return address;
}

#endif

namespace {
struct ReferenceImage
{
    std::string label;
    std::vector<unsigned char> rgba;
};

std::vector<ReferenceImage> referenceImages;
size_t comparisonIndex = 0;
bool recordReference = true;
unsigned expectedFramesInFlight = 1;

unsigned recordingWorkerLimit(unsigned cores)
{
    return cores > 5 ? 5 : (cores ? cores : 1);
}

void dispatchFailures(SDL_Window *window)
{
#ifdef VULKAN_BACKEND_TEST_DISPATCH
    // Fail at each dispatch stage, including after vkCreateDevice succeeds but
    // before any GPU work exists. Teardown must not call unresolved functions.
    char const *commands[] = { "vkCreateInstance", "vkEnumeratePhysicalDevices", "vkWaitForFences" };
    for (auto command : commands)
    {
        missingEntryPoint = command;
        if (vulkanCreate(window, 64, 64, 0) || vulkanActive())
        {
            std::fprintf(stderr, "FAIL: missing entry point accepted: %s\n", command);
            std::exit(1);
        }
        vulkanDestroy();
        missingEntryPoint = nullptr;
        if (!vulkanCreate(window, 64, 64, 0))
        {
            std::fprintf(stderr, "FAIL: cannot recover after missing entry point: %s\n", command);
            std::exit(1);
        }
        vulkanDestroy();
    }
    std::puts("PASS: missing global/instance/device entry points fail cleanly and recover");
#else
    (void)window;
#endif
}

VulkanDrawState defaults(int width = 64, int height = 64)
{
    VulkanDrawState state = {};
    state.viewport[2] = width;
    state.viewport[3] = height;
    state.topology = GL_TRIANGLES;
    state.depthFunc = GL_LESS;
    state.depthRange[1] = 1.f;
    state.depthWrite = true;
    state.blendSrc = GL_SRC_ALPHA;
    state.blendDst = GL_ONE_MINUS_SRC_ALPHA;
    state.blendEquation = GL_FUNC_ADD;
    state.frontFace = GL_CCW;
    state.cullFace = GL_BACK;
    state.polygonMode = GL_FILL;
    state.stencilFunc = GL_ALWAYS;
    state.stencilFail = state.stencilDepthFail = state.stencilPass = GL_KEEP;
    state.stencilCompareMask = state.stencilWriteMask = 255;
    state.lineWidth = 1.f;
    for (unsigned i = 0; i < 4; ++i)
    {
        state.colorWrite[i] = true;
        state.uniforms.modelView[i * 5] = state.uniforms.projection[i * 5] = state.uniforms.rotation[i * 5] = 1.f;
        for (unsigned j = 0; j < 3; ++j) state.uniforms.textureMatrix[j][i * 5] = 1.f;
    }
    for (auto &sample : state.samplers)
    {
        sample.minFilter = sample.magFilter = GL_NEAREST;
        sample.wrapS = sample.wrapT = GL_CLAMP_TO_EDGE;
        sample.anisotropy = 1.f;
        sample.maxLod = 1000.f;
    }
    return state;
}

void require(bool condition, char const *message)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        vulkanDestroy();
        SDL_Quit();
        std::exit(1);
    }
}

void triangle(VulkanDrawState const &state, float r, float g, float b, float a = 1.f, float z = 0.f)
{
    VulkanVertex vertices[3] = {};
    float const positions[3][2] = { { -1.f, -1.f }, { 3.f, -1.f }, { -1.f, 3.f } };
    for (unsigned i = 0; i < 3; ++i)
    {
        vertices[i].position[0] = positions[i][0];
        vertices[i].position[1] = positions[i][1];
        vertices[i].position[2] = z;
        vertices[i].position[3] = 1.f;
        vertices[i].color[0] = r;
        vertices[i].color[1] = g;
        vertices[i].color[2] = b;
        vertices[i].color[3] = a;
        vertices[i].texcoord[0][0] = (positions[i][0] + 1.f) * 0.5f;
        vertices[i].texcoord[0][1] = (positions[i][1] + 1.f) * 0.5f;
        vertices[i].texcoord[0][3] = 1.f;
    }
    vulkanDraw(vertices, 3, state);
    require(vulkanActive(), "draw must leave the renderer active");
}

void pixel(char const *label, int r, int g, int b, int x = 32, int y = 32)
{
    unsigned char rgba[4] = {};
    require(vulkanReadPixels(x, y, 1, 1, rgba), "read back rendered pixel");
    if (std::abs(static_cast<int>(rgba[0]) - r) > 2 || std::abs(static_cast<int>(rgba[1]) - g) > 2 ||
        std::abs(static_cast<int>(rgba[2]) - b) > 2)
    {
        std::fprintf(stderr, "%s: expected RGB %d %d %d; actual RGBA %u %u %u %u\n",
                     label, r, g, b, rgba[0], rgba[1], rgba[2], rgba[3]);
        require(false, label);
    }
    std::printf("PASS: %s\n", label);
}

// Compare every channel, including alpha, against the same sequence recorded
// with one worker. A few sampled pixels would miss reordered transparent draws
// or a draw packet accidentally retaining a caller's mutable state.
void compareImage(char const *label, int width = 64, int height = 64)
{
    std::vector<unsigned char> rgba(static_cast<size_t>(width) * height * 4);
    require(vulkanReadPixels(0, 0, width, height, rgba.data()), "read complete comparison image");
    if (recordReference)
    {
        referenceImages.push_back({ label, rgba });
        std::printf("REFERENCE: %s\n", label);
        return;
    }
    require(comparisonIndex < referenceImages.size(), "matching reference image exists");
    ReferenceImage const &reference = referenceImages[comparisonIndex++];
    require(reference.label == label, "comparison checkpoints retain their order");
    require(reference.rgba.size() == rgba.size(), "comparison image dimensions agree");
    if (rgba != reference.rgba)
    {
        size_t offset = 0;
        while (rgba[offset] == reference.rgba[offset]) ++offset;
        std::fprintf(stderr, "%s: pixel (%zu,%zu) channel %zu differs: single=%u parallel=%u\n",
                     label, offset / 4 % width, offset / 4 / width, offset % 4,
                     reference.rgba[offset], rgba[offset]);
        require(false, "single-worker and parallel images must match exactly");
    }
    std::printf("PASS: exact single/parallel image match: %s\n", label);
}

void orderingAndBarriers()
{
    VulkanDrawState state = defaults();
    float const black[] = { 0.f, 0.f, 0.f, 1.f };
    float const blue[] = { 0.f, 0.f, 1.f, 1.f };
    vulkanClear(GL_COLOR_BUFFER_BIT, black, 1.f, 0, state);
    state.blend = state.scissorTest = true;
    state.scissor[2] = state.scissor[3] = 4;
    // Each pass touches all 256 tiles. Different overlapping alpha colors make
    // the original command order observable across worker chunk boundaries.
    for (unsigned pass = 0; pass < 12; ++pass)
        for (unsigned tile = 0; tile < 256; ++tile)
        {
            state.scissor[0] = (tile % 16) * 4;
            state.scissor[1] = (tile / 16) * 4;
            triangle(state, ((pass + tile) % 7) / 6.f, ((pass * 3 + tile) % 5) / 4.f,
                     ((pass * 5 + tile) % 11) / 10.f, 0.25f);
        }
    pixel("transparent painter order", 118, 124, 88, 1, 1);
    compareImage("overlapping transparent draws and mutable per-draw state");

    state = defaults();
    vulkanClear(GL_COLOR_BUFFER_BIT, black, 1.f, 0, state);
    unsigned char const red[] = { 255, 0, 0, 255 };
    unsigned char const green[] = { 0, 255, 0, 255 };
    unsigned char const yellow[] = { 255, 255, 0, 255 };
    vulkanUploadTexture(7, 0, 1, 1, red);
    state.samplers[0].texture = 7;
    state.uniforms.fixed[0] = 1.f;
    state.scissorTest = true;
    state.scissor[2] = 16;
    state.scissor[3] = 64;
    for (unsigned i = 0; i < 512; ++i) triangle(state, 1.f, 1.f, 1.f);
    // Uploading the same image must wait for the queued red draws, even though
    // their descriptor refers to the image that is about to become green.
    vulkanUploadTextureRegion(7, 0, 0, 0, 1, 1, green);
    state.scissor[0] = 16;
    for (unsigned i = 0; i < 512; ++i) triangle(state, 1.f, 1.f, 1.f);
    state.scissor[0] = 32;
    vulkanClear(GL_COLOR_BUFFER_BIT, blue, 1.f, 0, state);
    // Destroy/reuse of a texture ID must preserve already queued descriptors.
    vulkanDeleteTexture(7);
    vulkanUploadTexture(7, 0, 1, 1, yellow);
    state.scissor[0] = 48;
    for (unsigned i = 0; i < 512; ++i) triangle(state, 1.f, 1.f, 1.f);
    pixel("queued draws before texture mutation", 255, 0, 0, 8, 32);
    pixel("queued draws before texture deletion", 0, 255, 0, 24, 32);
    pixel("clear ordered between draw batches", 0, 0, 255, 40, 32);
    pixel("texture ID reuse after queued draws", 255, 255, 0, 56, 32);
    compareImage("texture uploads, deletion, clear and readback boundaries");
    // Start a new batch after the readback drained the prior workers.
    state.uniforms.fixed[0] = 0.f;
    state.blend = true;
    for (unsigned i = 0; i < 512; ++i) triangle(state, 1.f, 0.f, 0.f, 0.125f);
    compareImage("draws resume after readback");
    vulkanDeleteTexture(7);
}

void streamRollover()
{
    VulkanDrawState state = defaults();
    float const black[] = { 0.f, 0.f, 0.f, 1.f };
    triangle(state, 0.f, 0.f, 1.f);
    require(vulkanPresent(), "queue a frame before overflowing the vertex stream");
    vulkanClear(GL_COLOR_BUFFER_BIT, black, 1.f, 0, state);
    state.scissorTest = true;
    state.scissor[2] = state.scissor[3] = 1;
    // More than 64 MiB of vertices without a present/readback exercises stream
    // retirement independently of descriptor exhaustion. Only one triangle in
    // each packet covers a pixel; the rest are valid degenerate triangles.
    std::vector<VulkanVertex> vertices(12288);
    for (auto &vertex : vertices) vertex.position[3] = 1.f;
    vertices[0].position[0] = vertices[0].position[1] = -1.f;
    vertices[1].position[0] = 3.f;
    vertices[1].position[1] = -1.f;
    vertices[2].position[0] = -1.f;
    vertices[2].position[1] = 3.f;
    for (unsigned draw = 0; draw < 80; ++draw)
    {
        state.scissor[0] = draw % 64;
        state.scissor[1] = draw / 64;
        for (unsigned i = 0; i < 3; ++i)
        {
            vertices[i].color[0] = float((draw + 1) & 1);
            vertices[i].color[1] = float(((draw + 1) >> 1) & 1);
            vertices[i].color[2] = float(((draw + 1) >> 2) & 1);
            vertices[i].color[3] = 1.f;
        }
        vulkanDraw(vertices.data(), static_cast<unsigned>(vertices.size()), state);
    }
    pixel("stream rollover preserves first packet", 255, 0, 0, 0, 0);
    pixel("stream rollover preserves earlier packet", 0, 255, 0, 1, 0);
    pixel("stream rollover preserves later packet", 255, 255, 0, 10, 1);
    compareImage("vertex stream rollover with queued packets");
}

void consecutivePresents()
{
    VulkanDrawState state = defaults();
    float const black[] = { 0.f, 0.f, 0.f, 1.f };
    vulkanClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, black, 1.f, 0, state);
    vulkanFinish();
    VulkanSubmissionStats before = {};
    vulkanGetSubmissionStats(&before);
    require(before.framesInFlight == expectedFramesInFlight, "requested submission ring size is active");
    require(before.pendingSubmissions == 0, "Finish completes every previously queued submission");
#ifdef VULKAN_BACKEND_TEST_DISPATCH
    fenceAudit = FenceAudit();
    fenceAudit.enabled = true;
#endif
    state.scissorTest = true;
    state.scissor[2] = state.scissor[3] = 8;
    // Preserve earlier tiles instead of clearing every frame. This catches
    // attachment contents lost when rotating slots and unsafe command/stream
    // reuse. No readback, Finish, upload, or resize serializes these presents.
    for (unsigned frame = 0; frame < 48; ++frame)
    {
        state.scissor[0] = (frame % 8) * 8;
        state.scissor[1] = (frame / 8) * 8;
        for (unsigned draw = 0; draw < 96; ++draw)
        {
            unsigned const color = frame + draw + 1;
            triangle(state, float(color & 1), float((color >> 1) & 1), float((color >> 2) & 1));
        }
        require(vulkanPresent(), "present consecutive frames without CPU readback or Finish");
    }
    VulkanSubmissionStats queued = {};
    vulkanGetSubmissionStats(&queued);
#ifdef VULKAN_BACKEND_TEST_DISPATCH
    fenceAudit.enabled = false;
    require(fenceAudit.queueIdles == 0 && fenceAudit.deviceIdles == 0,
            "steady presentation never idles the whole Vulkan queue or device");
    require(fenceAudit.submissions >= 48 && fenceAudit.unfencedSubmissions == 0,
            "every rendering submission carries a retirement fence");
    require(fenceAudit.unsafeResets == 0 && fenceAudit.unsafeSubmissions == 0,
            "slot fences are completed before reset or reuse");
    require(fenceAudit.fences.size() >= expectedFramesInFlight, "consecutive frames rotate through the submission ring");
    std::printf("PASS: %zu distinct submission fences, %llu waits, %llu NOT_READY observations; "
                "at most %u submitted fences observed unsignaled (not a GPU execution-overlap measurement)\n",
                fenceAudit.fences.size(), static_cast<unsigned long long>(fenceAudit.waits),
                static_cast<unsigned long long>(fenceAudit.notReadyObservations), fenceAudit.maxObservedUnsignaled);
#endif
    require(queued.presents >= before.presents + 48 && queued.submissions >= before.submissions + 48,
            "all asynchronous test frames were submitted and presented");
    require(queued.maxPendingSubmissions <= expectedFramesInFlight,
            "logical pending submissions stay within the configured ring");
    require(queued.queueIdleWaits == before.queueIdleWaits && queued.deviceIdleWaits == before.deviceIdleWaits,
            "submission diagnostics confirm no steady-state queue or device idle");
    pixel("early partial frame survives slot rotation", 255, 0, 0, 12, 4);
    pixel("another early partial frame survives slot rotation", 0, 255, 0, 20, 4);
    pixel("last partial frame is visible to synchronous readback", 255, 255, 255, 60, 44);
    compareImage("48 consecutive partial-frame presents without readback");
    vulkanFinish();
    VulkanSubmissionStats finished = {};
    vulkanGetSubmissionStats(&finished);
    require(finished.pendingSubmissions == 0 && finished.completedSubmissions == finished.submissions,
            "Finish waits for every submission, including earlier ring slots");
    std::printf("PASS: %u frame slots; peak logical pending submissions %u, driver-observed unsignaled %u\n",
                finished.framesInFlight, finished.maxPendingSubmissions, finished.maxObservedUnsignaled);

    // Mutate and retire sampled images with older submissions still queued.
    // Their already rendered tiles must retain the old texels after ID reuse.
    state = defaults();
    vulkanClear(GL_COLOR_BUFFER_BIT, black, 1.f, 0, state);
    unsigned char const colors[3][4] = { {255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255} };
    vulkanUploadTexture(17, 0, 1, 1, colors[0]);
    state.uniforms.fixed[0] = 1.f;
    state.samplers[0].texture = 17;
    state.scissorTest = true;
    state.scissor[2] = 16;
    state.scissor[3] = 64;
    for (unsigned frame = 0; frame < 3; ++frame)
    {
        if (frame == 1) vulkanUploadTextureRegion(17, 0, 0, 0, 1, 1, colors[1]);
        if (frame == 2)
        {
            vulkanDeleteTexture(17);
            vulkanUploadTexture(17, 0, 1, 1, colors[2]);
        }
        state.scissor[0] = frame * 16;
        for (unsigned draw = 0; draw < 96; ++draw) triangle(state, 1.f, 1.f, 1.f);
        require(vulkanPresent(), "present sampled images before their mutation or retirement");
    }
    vulkanDeleteTexture(17);
    pixel("pending texture mutation preserves earlier red tile", 255, 0, 0, 8, 32);
    pixel("pending texture deletion preserves earlier green tile", 0, 255, 0, 24, 32);
    pixel("pending texture ID reuse displays new blue tile", 0, 0, 255, 40, 32);
    compareImage("texture mutation and retirement across queued submissions");
    vulkanFinish();
    vulkanGetSubmissionStats(&finished);
    require(finished.pendingSubmissions == 0 && finished.pendingRetiredImages == 0,
            "Finish drains both submitted work and retired texture resources");
    state = defaults();
    triangle(state, 1.f, 0.f, 1.f);
    uint64_t const submissionsBeforeFlush = finished.submissions;
    vulkanFlush();
    vulkanGetSubmissionStats(&finished);
    require(finished.submissions > submissionsBeforeFlush, "Flush submits pending drawing commands");
    pixel("synchronous readback observes asynchronously flushed drawing", 255, 0, 255);
    compareImage("Flush followed by synchronous readback");
}

void checkRecordingWorkers(unsigned workerCount)
{
    vulkanFinish();
    VulkanRecordingStats stats = {};
    vulkanGetRecordingStats(&stats);
    require(stats.workerCount == workerCount, "requested recording worker count is active");
    require(stats.startedWorkers == workerCount, "large batches start every requested worker");
    require(stats.backgroundWorkerCount == workerCount - 1 && stats.startedBackgroundWorkers == workerCount - 1,
            "total recorders consist of the caller and the requested background threads");
    require(stats.callerThreadId == static_cast<uint64_t>(SDL_ThreadID()), "recording caller identity is correct");
    require(stats.workerDraws.size() == stats.startedWorkers && stats.workerThreadIds.size() == stats.startedWorkers &&
            stats.workerRecordNanoseconds.size() == stats.startedWorkers, "worker diagnostic vectors match started workers");
    require(stats.batches && stats.secondaryBuffers && stats.draws,
            "test draws reached secondary command buffer recording");
    uint64_t recordedDraws = 0;
    for (unsigned i = 0; i < workerCount; ++i)
    {
        require(stats.workerDraws[i] > 0, "each recording worker recorded draws");
        require(stats.workerRecordNanoseconds[i] > 0, "each recording worker spent time recording");
        recordedDraws += stats.workerDraws[i];
        std::printf("Worker %u: thread %llu, %llu draws, %.3f ms recording\n", i,
                    static_cast<unsigned long long>(stats.workerThreadIds[i]),
                    static_cast<unsigned long long>(stats.workerDraws[i]),
                    stats.workerRecordNanoseconds[i] / 1000000.0);
        if (i > 0)
        {
            require(stats.workerThreadIds[i] != static_cast<uint64_t>(SDL_ThreadID()),
                    "parallel recording occurs off the calling thread");
            for (unsigned previous = 0; previous < i; ++previous)
                require(stats.workerThreadIds[i] != stats.workerThreadIds[previous],
                        "each worker records on a distinct thread");
        }
        else
            require(stats.workerThreadIds[i] == static_cast<uint64_t>(SDL_ThreadID()),
                    "recorder zero is always the calling thread, including parallel batches");
    }
    require(recordedDraws == stats.draws, "workers account for every recorded draw");
    require(stats.peakActiveRecorders <= workerCount, "active recorders respect configured worker count");
    require(stats.peakActiveRecorders >= (workerCount > 1 ? 2u : 1u),
            "multiple workers actually overlap command buffer recording");
    require(workerCount > 1 ? stats.callerParallelBatches > 0 : stats.callerParallelBatches == 0,
            "the caller itself participates in observed parallel recording");
    std::printf("PASS: %u recorders (caller + %u background), peak overlap %u, %llu draws in %llu secondary buffers\n",
                stats.workerCount, stats.backgroundWorkerCount, stats.peakActiveRecorders, static_cast<unsigned long long>(stats.draws),
                static_cast<unsigned long long>(stats.secondaryBuffers));
}


void realityMaterials()
{
    auto state = defaults();
    state.uniforms.misc[3] = 4.f;
    // Duke64 supplies a precomposed projection and raw texture coordinates.
    // These deliberately non-identity legacy matrices must not be applied twice.
    state.uniforms.modelView[12] = 100.f;
    state.uniforms.textureMatrix[0][12] = 0.5f;
    state.samplers[0].texture = 42;
    unsigned char const texel[] = {128, 64, 192, 128};
    vulkanUploadTexture(42, 0, 1, 1, texel);
    triangle(state, 0.5f, 0.25f, 1.f, 0.5f);
    pixel("Duke64 texture modulation and precomposed transform", 64, 16, 192);
    unsigned char rgba[4];
    require(vulkanReadPixels(32, 32, 1, 1, rgba), "read Duke64 material alpha");
    require(std::abs(int(rgba[3]) - 64) <= 2, "Duke64 multiplies texture and vertex alpha");

    state.uniforms.effects[0] = 1.f; // First combiner color: red.
    state.uniforms.npot[2] = 1.f; // Second combiner color: blue.
    state.uniforms.misc[0] = 1.f;
    triangle(state, 0.5f, 0.25f, 1.f, 0.5f);
    pixel("Duke64 intensity combiner interpolates colors without vertex RGB", 127, 0, 128);
    state.uniforms.misc[0] = 0.5f;
    triangle(state, 0.5f, 0.25f, 1.f, 0.5f);
    pixel("Duke64 combiner blends regular and intensity materials", 95, 8, 160);

    float const green[] = {0.f, 1.f, 0.f, 1.f};
    vulkanClear(GL_COLOR_BUFFER_BIT, green, 1.f, 0, state);
    state.uniforms.misc[2] = 1.f;
    state.uniforms.fixed[2] = GL_GREATER;
    state.uniforms.fog[3] = 0.3f;
    triangle(state, 1.f, 1.f, 1.f, 0.5f);
    pixel("Duke64 alpha test uses combined texture and vertex alpha", 0, 255, 0);

    unsigned char const repeatTexture[] = {255, 0, 0, 255, 0, 0, 255, 255};
    vulkanUploadTexture(42, 0, 2, 1, repeatTexture);
    state.uniforms.misc[0] = state.uniforms.misc[2] = 0.f;
    state.samplers[0].wrapS = GL_REPEAT;
    NativeVertex vertices[3] = {};
    float const positions[3][2] = {{-1.f, -1.f}, {3.f, -1.f}, {-1.f, 3.f}};
    for (unsigned i = 0; i < 3; ++i)
    {
        vertices[i].position[0] = positions[i][0];
        vertices[i].position[1] = positions[i][1];
        vertices[i].position[3] = 1.f;
        std::fill(vertices[i].color, vertices[i].color + 4, 1.f);
        vertices[i].texcoord[0][0] = 1.25f;
        vertices[i].texcoord[0][1] = 0.5f;
        vertices[i].texcoord[0][3] = 1.f;
    }
    vulkanDraw(vertices, 3, state);
    pixel("Duke64 repeats raw texture coordinates", 255, 0, 0);
    state.uniforms.palswapSizeClamp[2] = 1.f;
    vulkanDraw(vertices, 3, state);
    pixel("Duke64 per-axis texture clamp overrides wrapping", 0, 0, 255);
    vulkanDeleteTexture(42);
}

void run(SDL_Window *window, unsigned workerCount)
{
    require(vulkanCreate(window, 64, 64, 0), "create native Vulkan renderer");
    require(SDL_GL_GetCurrentContext() == nullptr, "native Vulkan requires no OpenGL context");
    realityMaterials();
    VulkanDrawState state = defaults();
    float const blue[] = { 0.f, 0.f, 1.f, 1.f };
    float const black[] = { 0.f, 0.f, 0.f, 1.f };
    vulkanClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, blue, 1.f, 0, state);
    pixel("color clear", 0, 0, 255);
    triangle(state, 1.f, 0.f, 0.f);
    pixel("triangle rasterization", 255, 0, 0);

    vulkanClear(GL_COLOR_BUFFER_BIT, blue, 1.f, 0, state);
    state.cull = true;
    triangle(state, 1.f, 0.f, 0.f);
    pixel("CCW front face survives backface culling", 255, 0, 0);
    state.cullFace = GL_FRONT;
    triangle(state, 0.f, 1.f, 0.f);
    pixel("front face culling", 255, 0, 0);
    state.cull = false;

    state.depthTest = true;
    triangle(state, 0.f, 1.f, 0.f, 1.f, -0.5f);
    triangle(state, 1.f, 0.f, 0.f, 1.f, 0.5f);
    pixel("depth occlusion", 0, 255, 0);
    state.depthTest = false;
    triangle(state, 1.f, 0.f, 0.f, 1.f, 2.f);
    pixel("far-plane clipping", 0, 255, 0);
    if (vulkanDepthClampSupported())
    {
        state.depthClamp = true;
        triangle(state, 1.f, 0.f, 0.f, 1.f, 2.f);
        pixel("depth clamping", 255, 0, 0);
        state.depthClamp = false;
        triangle(state, 0.f, 1.f, 0.f);
    }
    state.blend = true;
    triangle(state, 1.f, 0.f, 0.f, 0.5f);
    pixel("source alpha blending", 128, 127, 0);
    state.blendSrc = state.blendDst = GL_ONE;
    state.blendEquation = GL_FUNC_REVERSE_SUBTRACT;
    triangle(state, 0.25f, 0.f, 0.f);
    pixel("reverse subtract tint blending", 64, 127, 0);
    state = defaults();

    state.scissorTest = true;
    state.scissor[0] = state.scissor[1] = 0;
    state.scissor[2] = state.scissor[3] = 16;
    vulkanClear(GL_COLOR_BUFFER_BIT, blue, 1.f, 0, state);
    pixel("scissor bottom-left origin", 0, 0, 255, 8, 8);
    pixel("scissor preserves other pixels", 64, 127, 0, 8, 56);
    state = defaults();

    unsigned char const texture[] = { 255, 0, 0, 255, 0, 255, 0, 255,
                                      0, 0, 255, 255, 255, 255, 255, 255 };
    vulkanUploadTexture(1, 0, 2, 2, texture);
    state.samplers[0].texture = 1;
    state.uniforms.fixed[0] = 1.f;
    triangle(state, 1.f, 1.f, 1.f);
    pixel("texture bottom-left origin", 255, 0, 0, 8, 8);
    pixel("texture top-left orientation", 0, 0, 255, 8, 56);
    pixel("texture bottom-right orientation", 0, 255, 0, 56, 8);
    unsigned char const yellow[] = { 255, 255, 0, 255 };
    // Exercise an upload in the middle of an unsubmitted render pass.
    triangle(state, 1.f, 1.f, 1.f);
    vulkanUploadTextureRegion(1, 0, 0, 1, 1, 1, yellow);
    triangle(state, 1.f, 1.f, 1.f);
    pixel("subimage upload between draws", 255, 255, 0, 8, 56);
    pixel("subimage preserves other texels", 0, 255, 0, 56, 8);
    vulkanUploadTexture(1, 1, 1, 1, yellow);
    state.samplers[0].minFilter = GL_NEAREST_MIPMAP_NEAREST;
    state.samplers[0].minLod = state.samplers[0].maxLod = 1.f;
    triangle(state, 1.f, 1.f, 1.f);
    pixel("explicit mip level and sampler LOD limits", 255, 255, 0);
    state = defaults();

    // A tall NPOT texture exercises multiple staging copies and the final short
    // row range. Check actual texels around its far edge, not an aggregate image.
    int const largeWidth = 1026, largeHeight = 1027;
    std::vector<unsigned char> largeTexture(static_cast<size_t>(largeWidth) * largeHeight * 4, 255);
    for (int row = 0; row < largeHeight; ++row)
        for (int column = 0; column < largeWidth; ++column)
        {
            auto texel = largeTexture.data() + (static_cast<size_t>(row) * largeWidth + column) * 4;
            texel[0] = row == 0 || row == largeHeight - 2 ? 255 : 0;
            texel[1] = row == 0 ? 0 : 255;
            texel[2] = row == largeHeight - 1 ? 255 : 0;
        }
    vulkanUploadTexture(2, 0, largeWidth, largeHeight, largeTexture.data());
    state.samplers[0].texture = 2;
    state.uniforms.fixed[0] = 1.f;
    state.uniforms.textureMatrix[0][5] = 0.f;
    int const checkedRows[] = { 0, largeHeight / 2, largeHeight - 2, largeHeight - 1 };
    int const expectedColors[][3] = { { 255, 0, 0 }, { 0, 255, 0 }, { 255, 255, 0 }, { 0, 255, 255 } };
    for (unsigned i = 0; i < sizeof(checkedRows) / sizeof(checkedRows[0]); ++i)
    {
        state.uniforms.textureMatrix[0][13] = (checkedRows[i] + 0.5f) / largeHeight;
        triangle(state, 1.f, 1.f, 1.f);
        pixel("large NPOT texture row", expectedColors[i][0], expectedColors[i][1], expectedColors[i][2]);
    }
    int const regionWidth = largeWidth - 2, regionHeight = largeHeight - 2;
    largeTexture.assign(static_cast<size_t>(regionWidth) * regionHeight * 4, 255);
    for (size_t i = 1; i < largeTexture.size(); i += 4) largeTexture[i] = 0;
    vulkanUploadTextureRegion(2, 0, 1, 1, regionWidth, regionHeight, largeTexture.data());
    state.uniforms.textureMatrix[0][13] = (largeHeight - 1.5f) / largeHeight;
    triangle(state, 1.f, 1.f, 1.f);
    pixel("large subimage final staging chunk", 255, 0, 255);
    state.uniforms.textureMatrix[0][0] = 0.f;
    state.uniforms.textureMatrix[0][12] = 0.5f / largeWidth;
    triangle(state, 1.f, 1.f, 1.f);
    pixel("large subimage preserves left edge", 255, 255, 0);
    state.uniforms.textureMatrix[0][12] = 0.5f;
    state.uniforms.textureMatrix[0][13] = (largeHeight - 0.5f) / largeHeight;
    triangle(state, 1.f, 1.f, 1.f);
    pixel("large subimage preserves final row", 0, 255, 255);
    vulkanDeleteTexture(2);
    state = defaults();

    vulkanClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, blue, 1.f, 3, state);
    state.stencilTest = true;
    state.stencilFunc = GL_EQUAL;
    state.stencilReference = 3;
    triangle(state, 1.f, 0.f, 0.f);
    pixel("stencil comparison accepts matching value", 255, 0, 0);
    state.stencilReference = 1;
    triangle(state, 0.f, 1.f, 0.f);
    pixel("stencil comparison rejects differing value", 255, 0, 0);
    state.stencilWriteMask = 1;
    vulkanClear(GL_STENCIL_BUFFER_BIT, black, 1.f, 0, state);
    state.stencilReference = 2;
    triangle(state, 0.f, 1.f, 0.f);
    pixel("masked stencil clear preserves other bits", 0, 255, 0);
    state = defaults();
    state.colorWrite[0] = state.colorWrite[2] = state.colorWrite[3] = false;
    vulkanClear(GL_COLOR_BUFFER_BIT, blue, 1.f, 0, state);
    pixel("masked color clear", 0, 0, 0);
    state = defaults();
    require(vulkanPresent(), "present rendered image");

    orderingAndBarriers();
    consecutivePresents();
    streamRollover();

    // Exhaust a descriptor pool without a readback or explicit finish. This
    // catches accidental reuse of descriptors/vertices while the GPU reads them.
    state.scissorTest = true;
    state.scissor[2] = state.scissor[3] = 1;
    require(vulkanPresent(), "queue a frame before descriptor rollover");
    for (unsigned i = 0; i < 16400; ++i)
    {
        state.scissor[0] = i % 64;
        state.scissor[1] = (i / 64) % 64;
        unsigned const color = i / 4096 + i + 1;
        triangle(state, float(color & 1), float((color >> 1) & 1), float((color >> 2) & 1));
    }
    pixel("descriptor rollover preserves draw order", 255, 0, 255, 0, 0);
    compareImage("descriptor rollover with queued packets");
    require(vulkanPresent(), "present after descriptor rollover");

    SDL_SetWindowSize(window, 96, 96);
    SDL_PumpEvents();
    require(vulkanResize(96, 96), "recreate swapchain after resize");
    state = defaults(96, 96);
    triangle(state, 0.f, 1.f, 0.f);
    pixel("resized render target", 0, 255, 0, 80, 80);
    compareImage("resized render target", 96, 96);
    require(vulkanPresent(), "present resized swapchain");
    vulkanSetVsync(1);
    triangle(state, 0.f, 0.f, 1.f);
    pixel("vsync swapchain recreation", 0, 0, 255);
    require(vulkanPresent(), "present after changing vsync");
    require(vulkanResize(0, 0), "suspend a zero-sized render target with submitted frames");
    require(vulkanPresent(), "presentation tolerates a suspended render target");
    require(vulkanResize(96, 96), "restore the render target after suspension");
    triangle(state, 0.f, 1.f, 1.f);
    pixel("restored render target after suspension", 0, 255, 255, 80, 80);
    compareImage("suspend and restore with submitted frames", 96, 96);
    vulkanDeleteTexture(1);
    checkRecordingWorkers(workerCount);
    vulkanDestroy();
    require(!vulkanActive(), "destroy resets renderer state");
    require(vulkanCreate(window, 96, 96, 0), "recreate backend after teardown");
    triangle(state, 1.f, 0.f, 0.f);
    pixel("backend recreation", 255, 0, 0);
    compareImage("backend recreation", 96, 96);
    // Deliberately reject an invalid upload: ownership must remain Vulkan so
    // SDL cannot dispatch OpenGL calls after a runtime renderer failure.
    std::puts("Checking runtime failure ownership (one invalid-subimage diagnostic is expected)");
    for (unsigned i = 0; i < 512; ++i) triangle(state, 0.f, 1.f, 0.f);
    vulkanUploadTextureRegion(999, 0, 0, 0, 1, 1, yellow);
    require(vulkanActive(), "failed backend retains Vulkan window ownership");
    require(!vulkanPresent(), "runtime failure propagates through presentation");
    vulkanDestroy();
    require(!vulkanActive(), "failed renderer teardown releases ownership");
    require(vulkanCreate(window, 96, 96, 0), "recreate workers after failed renderer teardown");
    triangle(state, 0.f, 0.f, 1.f);
    pixel("workers recover after failed renderer teardown", 0, 0, 255);
    compareImage("recreation after failure with pending draws", 96, 96);
    require(vulkanPresent(), "present after failed renderer teardown and recreation");
    vulkanDestroy();
}

// The constant-colored geometry removes texture/shade variation from AO checks.
// A flat front-facing wall must remain unoccluded. Two planes meeting in a
// 90-degree concave corner must darken only near their common vertical edge.
void ambientFrame(int32_t width, int32_t height, bool corner, bool apply, float strength = 1.f, bool eligible = true, bool hud = false, bool inset = false,
                  bool isolated = false, uint32_t leftVoxelId = 0, uint32_t rightVoxelId = 0)
{
    VulkanDrawState state = defaults(width, height);
    float const background[] = { 0.12f, 0.23f, 0.34f, 1.f };
    vulkanClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT,
                background, 1.f, 0, state);
    state.depthTest = true;
    state.stencilTest = true;
    state.stencilWriteMask = kAmbientOcclusionWorldStencil | kAmbientOcclusionVoxelStencil;
    state.stencilPass = GL_REPLACE;
    if (isolated)
    {
        state.scissorTest = true;
        state.scissor[0] = width / 2;
        state.scissor[1] = height / 2;
        state.scissor[2] = state.scissor[3] = 1;
    }
    if (inset)
    {
        state.viewport[0] = width / 8;
        state.viewport[1] = height / 8;
        state.viewport[2] = width * 3 / 4;
        state.viewport[3] = height * 3 / 4;
    }
    // Polymost's positive-Z perspective with near=1 and far=16; the backend preserves
    // this projection's depth regardless of depth-clip-control availability.
    std::fill(state.uniforms.projection, state.uniforms.projection + 16, 0.f);
    state.uniforms.projection[0] = state.uniforms.projection[5] = 1.f;
    state.uniforms.projection[10] = isolated ? 1.f : 17.f / 15.f;
    state.uniforms.projection[11] = 1.f;
    state.uniforms.projection[14] = isolated ? -2.f : -32.f / 15.f;

    auto wall = [&state, eligible](float left, float leftZ, float right, float rightZ, uint32_t voxelId)
    {
        state.stencilReference = eligible ? kAmbientOcclusionWorldStencil : 0;
        if (eligible && voxelId)
            state.stencilReference |= kAmbientOcclusionVoxelStencil;
        state.uniforms.voxelId[0]   = voxelId;
        float const positions[4][3] = {
            {left, -4.f, leftZ}, {right, -4.f, rightZ},
            {right, 4.f, rightZ}, {left, 4.f, leftZ}
        };
        unsigned const indices[] = {0, 1, 2, 0, 2, 3};
        VulkanVertex vertices[6] = {};
        for (unsigned i = 0; i < 6; ++i)
        {
            for (unsigned axis = 0; axis < 3; ++axis)
                vertices[i].position[axis] = positions[indices[i]][axis];
            vertices[i].position[3] = 1.f;
            vertices[i].color[0] = 0.8f;
            vertices[i].color[1] = 0.6f;
            vertices[i].color[2] = 0.4f;
            vertices[i].color[3] = 1.f;
        }
        vulkanDraw(vertices, 6, state);
    };
    if (corner)
    {
        wall(-2.f, 2.f, 0.f, 4.f, leftVoxelId);
        wall(0.f, 4.f, 2.f, 2.f, rightVoxelId);
    }
    else
        wall(-4.f, 4.f, 4.f, 4.f, leftVoxelId);
    if (apply)
        require(vulkanAmbientOcclusion(state.uniforms.projection, state.viewport, 2.f, strength, 0.06f),
                "apply native GPU ambient occlusion");
    if (hud)
    {
        // Draw after AO exactly as the game's HUD does. Its white/magenta bars
        // cross the otherwise-darkened corner so order mistakes are visible.
        state = defaults(width, height);
        state.scissorTest = true;
        state.scissor[0] = width / 4;
        state.scissor[1] = height / 8;
        state.scissor[2] = width / 2;
        state.scissor[3] = height / 8;
        triangle(state, 1.f, 1.f, 1.f);
        state.scissor[1] += height / 8;
        triangle(state, 1.f, 0.f, 1.f);
    }
}

std::vector<unsigned char> ambientImage(int width, int height)
{
    std::vector<unsigned char> image(static_cast<size_t>(width) * height * 4);
    require(vulkanReadPixels(0, 0, width, height, image.data()), "read AO comparison image");
    return image;
}

void ambientWriteImage(char const *label, int width, int height, std::vector<unsigned char> const &image)
{
    // Optional lossless evidence, no screenshot library/game assets required.
    char const *directory = std::getenv("NBLOOD_AO_TEST_OUTPUT");
    if (!directory || !*directory) return;
    std::string const path = std::string(directory) + "/" + label + ".ppm";
    FILE *file = std::fopen(path.c_str(), "wb");
    require(file != nullptr, "open AO evidence image in the supplied existing directory");
    std::fprintf(file, "P6\n%d %d\n255\n", width, height);
    // ReadPixels uses OpenGL's bottom-left origin; PPM files start at the top.
    for (int y = height - 1; y >= 0; --y)
        for (int x = 0; x < width; ++x)
            require(std::fwrite(&image[(size_t(y) * width + x) * 4], 1, 3, file) == 3,
                    "write AO evidence pixels");
    require(std::fclose(file) == 0, "close AO evidence image");
}

void ambientSceneChecks(int width, int height)
{
    ambientFrame(width, height, false, false);
    auto const flatOff = ambientImage(width, height);
    ambientFrame(width, height, false, true);
    auto const flatOn = ambientImage(width, height);
    for (size_t i = 0; i < flatOff.size(); ++i)
        require(std::abs(int(flatOff[i]) - int(flatOn[i])) <= 1,
                "a flat wall has no self-occlusion or alpha changes");

    ambientFrame(width, height, true, false);
    auto const cornerOff = ambientImage(width, height);
    ambientFrame(width, height, true, true);
    auto const cornerOn = ambientImage(width, height);
    unsigned maxDarkening = 0, changed = 0;
    double nearSum = 0, farSum = 0;
    unsigned nearCount = 0, farCount = 0;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
        {
            size_t const offset = (size_t(y) * width + x) * 4;
            require(cornerOn[offset + 3] == cornerOff[offset + 3], "AO preserves destination alpha");
            for (unsigned c = 0; c < 3; ++c)
                require(cornerOn[offset + c] <= cornerOff[offset + c] + 1,
                        "AO never brightens the constant-colored scene");
            if (y < height / 3 || y >= height * 2 / 3) continue;
            int const darkening = int(cornerOff[offset]) - int(cornerOn[offset]);
            if (x >= width * 7 / 16 && x < width * 9 / 16)
            {
                nearSum += darkening;
                ++nearCount;
                if (darkening >= 2) ++changed;
                maxDarkening = std::max(maxDarkening, unsigned(std::max(0, darkening)));
            }
            else if ((x >= width / 8 && x < width / 4) ||
                     (x >= width * 3 / 4 && x < width * 7 / 8))
            {
                farSum += darkening;
                ++farCount;
            }
        }
    require(maxDarkening >= 4 && changed > nearCount / 20,
            "the concave corner receives visible local occlusion");
    require(nearSum / nearCount > farSum / farCount + 0.5,
            "the corner darkens more than distant flat wall regions");
    std::printf("PASS: AO corner %dx%d: peak darkening %u, near mean %.3f, distant mean %.3f\n",
                width, height, maxDarkening, nearSum / nearCount, farSum / farCount);
    if (width == 160)
    {
        ambientWriteImage("flat-off", width, height, flatOff);
        ambientWriteImage("flat-on", width, height, flatOn);
        ambientWriteImage("corner-off", width, height, cornerOff);
        ambientWriteImage("corner-on", width, height, cornerOn);
    }

    // Both IDs have the same low byte, which catches a truncated ID comparison.
    constexpr uint32_t firstVoxelId = 0x100, secondVoxelId = 0x200, worldId = 0;

    auto const voxelCorner = [&](uint32_t leftId, uint32_t rightId)
    {
        ambientFrame(width, height, true, true, 1.f, true, false, false, false, leftId, rightId);
        return ambientImage(width, height);
    };
    require(voxelCorner(firstVoxelId, firstVoxelId) == cornerOff, "faces of the same voxel instance do not occlude each other");

    constexpr size_t  probeOffsetDivisor = 32, rgbaChannels = 4;
    constexpr uint8_t minimumDarkening = 2;

    size_t const center    = (static_cast<size_t>(height / 2) * width + width / 2) * rgbaChannels;
    size_t const offset    = (width / probeOffsetDivisor) * rgbaChannels;
    size_t const leftProbe = center - offset, rightProbe = center + offset;

    auto const darkensBothFaces = [&](std::vector<uint8_t> const &image)
    {
        return image[leftProbe] + minimumDarkening <= cornerOff[leftProbe] && image[rightProbe] + minimumDarkening <= cornerOff[rightProbe];
    };
    require(darkensBothFaces(voxelCorner(firstVoxelId, secondVoxelId)), "distinct voxel instances occlude each other");
    require(darkensBothFaces(voxelCorner(firstVoxelId, worldId)), "voxels and world geometry occlude each other");

    ambientFrame(width, height, true, true, 0.f);
    require(ambientImage(width, height) == cornerOff, "zero-strength AO is an exact bypass after prior use");
    ambientFrame(width, height, true, false);
    require(ambientImage(width, height) == cornerOff, "disabling AO restores exact original pixels");
    ambientFrame(width, height, true, true, 1.f, false);
    require(ambientImage(width, height) == cornerOff, "stencil-ineligible world content is excluded from AO");
    // A one-pixel silhouette has no valid neighboring depths. With an infinite
    // far plane, reconstructing those invalid depths would produce infinities.
    ambientFrame(width, height, false, false, 1.f, true, false, false, true);
    auto const isolatedOff = ambientImage(width, height);
    ambientFrame(width, height, false, true, 1.f, true, false, false, true);
    require(ambientImage(width, height) == isolatedOff,
            "isolated geometry with an infinite far plane has no invalid-depth artifacts");

    ambientFrame(width, height, true, false, 1.f, true, true);
    auto const hudOff = ambientImage(width, height);
    ambientFrame(width, height, true, true, 1.f, true, true);
    auto const hudOn = ambientImage(width, height);
    for (int y = height / 8; y < (height / 8) * 3; ++y)
        for (int x = width / 4; x < width * 3 / 4; ++x)
            for (unsigned c = 0; c < 4; ++c)
                require(hudOn[(size_t(y) * width + x) * 4 + c] == hudOff[(size_t(y) * width + x) * 4 + c],
                        "HUD drawn after AO remains byte-for-byte unchanged");

    ambientFrame(width, height, true, false, 1.f, true, false, true);
    auto const insetOff = ambientImage(width, height);
    ambientFrame(width, height, true, true, 1.f, true, false, true);
    auto const insetOn = ambientImage(width, height);
    unsigned insetChanges = 0;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
        {
            size_t const offset = (size_t(y) * width + x) * 4;
            bool const outside = x < width / 8 || x >= width * 7 / 8 ||
                                 y < height / 8 || y >= height * 7 / 8;
            for (unsigned c = 0; c < 4; ++c)
                if (outside)
                    require(insetOn[offset + c] == insetOff[offset + c], "AO respects the supplied world viewport");
            if (!outside && insetOn[offset] + 2 < insetOff[offset]) ++insetChanges;
        }
    require(insetChanges > 0, "offset viewport still receives corner occlusion");
    std::puts("PASS: AO flat wall, voxel instances, bypass/restore, mask exclusion, post-pass HUD and viewport boundaries");
}

void ambientOcclusion(SDL_Window *window)
{
    for (char const *slots : { "1", "2", "3" })
    {
        require(SDL_setenv("NBLOOD_VULKAN_FRAMES_IN_FLIGHT", slots, 1) == 0, "configure AO submission slots");
        require(SDL_setenv("NBLOOD_VULKAN_WORKERS", slots, 1) == 0, "configure AO recording workers");
        SDL_SetWindowSize(window, 160, 120);
        SDL_PumpEvents();
        require(vulkanCreate(window, 160, 120, 0), "create AO renderer");
        require(SDL_GL_GetCurrentContext() == nullptr, "native AO uses no OpenGL context");
        ambientSceneChecks(160, 120);
        // Warm all AO resources, then retain multiple frames without readbacks.
        ambientFrame(160, 120, true, true, 1.f, true, true);
        auto const expected = ambientImage(160, 120);
        VulkanSubmissionStats before = {}, after = {};
        vulkanGetSubmissionStats(&before);
        for (unsigned frame = 0; frame < 12; ++frame)
        {
            ambientFrame(160, 120, true, true, 1.f, true, true);
            require(vulkanPresent(), "present AO frames without CPU readback or Finish");
        }
        vulkanGetSubmissionStats(&after);
        require(before.queueIdleWaits == after.queueIdleWaits && before.deviceIdleWaits == after.deviceIdleWaits,
                "steady-state AO does not idle the queue or device");
        require(ambientImage(160, 120) == expected, "AO frame results remain exact across queued submissions");
        SDL_SetWindowSize(window, 240, 180);
        SDL_PumpEvents();
        require(vulkanResize(240, 180), "recreate AO targets after resize");
        ambientSceneChecks(240, 180);
        require(vulkanPresent(), "present resized AO targets");
        vulkanDestroy();
        std::printf("PASS: native AO with %s submission slots, queued frames, resize and teardown\n", slots);
    }
}

// The receiver and caster have separate projections from the camera and point
// light. In the offscreen case the complete caster lies outside the camera's
// frustum, but still blocks rays to the visible wall. Screen-space occlusion
// cannot satisfy this test.
enum class LightingMaterial { None, Indexed, Legacy };

constexpr uint32_t kLightingArt = 1101, kLightingPalswap = 1102, kLightingPalette = 1103;
constexpr uint32_t kLightingDarkArt = 1104, kLightingUnshadedArt = 1105;

struct LightingScene
{
    bool apply = true, shadows = true, eligible = true, hud = false, inset = false;
    bool offscreen = false, emptyMesh = false, zeroLights = false, zeroColor = false;
    bool movedLight = false, translatedWorld = false, darkSurfaces = false;
    float lightRadius = 8.f;
    LightingMaterial material = LightingMaterial::None;
};

void lightingFrame(int width, int height, LightingScene const &scene)
{
    VulkanDrawState state = defaults(width, height);
    float const background[] = { 0.12f, 0.23f, 0.34f, 0.7f };
    vulkanClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT,
                background, 1.f, 0, state);
    state.depthTest = true;
    state.stencilTest = true;
    state.stencilReference = scene.eligible ? 128 : 0;
    state.stencilWriteMask = 128;
    state.stencilPass = GL_REPLACE;
    if (scene.inset)
    {
        state.viewport[0] = width / 8;
        state.viewport[1] = height / 8;
        state.viewport[2] = width * 3 / 4;
        state.viewport[3] = height * 3 / 4;
    }
    std::fill(state.uniforms.projection, state.uniforms.projection + 16, 0.f);
    state.uniforms.projection[0] = state.uniforms.projection[5] = 1.f;
    state.uniforms.projection[10] = 17.f / 15.f;
    state.uniforms.projection[11] = 1.f;
    state.uniforms.projection[14] = -32.f / 15.f;
    bool const textured = scene.material != LightingMaterial::None;
    if (textured)
    {
        bool const indexed = scene.material == LightingMaterial::Indexed;
        state.uniforms.misc[0] = state.uniforms.misc[3] = 1.f;
        state.uniforms.correction[0] = state.uniforms.correction[1] = state.uniforms.correction[2] = 1.f;
        state.uniforms.npot[1] = state.uniforms.npot[3] = 1.f;
        state.uniforms.texturePosSize[2] = state.uniforms.texturePosSize[3] = 1.f;
        state.uniforms.palswapSizeClamp[2] = state.uniforms.palswapSizeClamp[3] = 1.f;
        state.uniforms.halfTexelPalswapPos[0] = indexed ? 0.5f : 0.25f;
        state.uniforms.halfTexelPalswapPos[1] = indexed ? 0.25f : 0.5f;
        state.uniforms.shadeNumVis[0] = 1.f;
        state.uniforms.shadeNumVis[1] = 2.f;
        state.uniforms.shadeNumVis[2] = 1.f;
        state.uniforms.voxelId[1] = 1u;
        if (indexed)
        {
            state.samplers[0].texture = kLightingArt;
            state.samplers[1].texture = kLightingPalswap;
            state.samplers[2].texture = kLightingPalette;
            state.uniforms.effects[1] = 1.f;
            state.uniforms.halfTexelPalswapPos[2] = 0.5f / 256.f;
            state.uniforms.halfTexelPalswapPos[3] = 0.25f;
            state.uniforms.palswapSizeClamp[0] = 255.f / 256.f;
            state.uniforms.palswapSizeClamp[1] = 0.5f;
        }
        else
        {
            state.samplers[0].texture = kLightingDarkArt;
            state.lightingMaterialSampler = state.samplers[0];
            state.lightingMaterialSampler.texture = kLightingUnshadedArt;
            state.uniforms.voxelId[2] = 1u;
        }
    }
    float eyeToWorld[16] = {};
    for (unsigned i = 0; i < 4; ++i) eyeToWorld[i * 5] = 1.f;
    if (scene.translatedWorld)
    {
        eyeToWorld[12] = 8.f;
        eyeToWorld[13] = -3.f;
        eyeToWorld[14] = 12.f;
    }
    std::vector<VulkanShadowVertex> shadowMesh;
    auto quad = [&state, &shadowMesh, &eyeToWorld, &scene](float left, float right, float bottom, float top, float z)
    {
        float const positions[4][3] = { {left, bottom, z}, {right, bottom, z},
                                         {right, top, z}, {left, top, z} };
        unsigned const indices[] = {0, 2, 1, 0, 3, 2};
        VulkanVertex vertices[6] = {};
        for (unsigned i = 0; i < 6; ++i)
        {
            VulkanShadowVertex shadow = {};
            for (unsigned axis = 0; axis < 3; ++axis)
            {
                vertices[i].position[axis] = positions[indices[i]][axis];
                shadow.position[axis] = positions[indices[i]][axis] + eyeToWorld[12 + axis];
            }
            vertices[i].position[3] = 1.f;
            vertices[i].texcoord[0][0] = indices[i] == 1 || indices[i] == 2 ? 1.f : 0.f;
            vertices[i].texcoord[0][1] = 0.5f;
            if (!scene.darkSurfaces)
            {
                vertices[i].color[0] = 0.35f;
                vertices[i].color[1] = 0.45f;
                vertices[i].color[2] = 0.55f;
            }
            vertices[i].color[3] = 0.7f;
            shadowMesh.push_back(shadow);
        }
        vulkanDraw(vertices, 6, state);
    };
    quad(-4.f, 4.f, -4.f, 4.f, 4.f);
    if (scene.offscreen) quad(-4.1f, -3.1f, -0.4f, 0.4f, 1.5f);
    else quad(-0.75f, -0.25f, -0.5f, 0.5f, 2.f);
    VulkanLight light = {};
    light.positionRadius[0] = scene.offscreen ? -6.f : (scene.movedLight ? 1.f : -1.f);
    light.positionRadius[2] = scene.offscreen ? 0.f : 1.f;
    light.positionRadius[3] = scene.offscreen ? 16.f : scene.lightRadius;
    for (unsigned axis = 0; axis < 3; ++axis) light.positionRadius[axis] += eyeToWorld[12 + axis];
    light.color[0] = textured ? 1.f : scene.zeroColor ? 0.f : 0.8f;
    light.color[1] = textured ? 1.f : scene.zeroColor ? 0.f : 0.5f;
    light.color[2] = textured ? 1.f : scene.zeroColor ? 0.f : 0.2f;
    light.color[3] = 1.f;
    if (scene.apply)
        require(vulkanRealtimeLighting(state.uniforms.projection, eyeToWorld, state.viewport,
                                       scene.zeroLights ? nullptr : &light, scene.zeroLights ? 0 : 1,
                                       scene.emptyMesh ? nullptr : shadowMesh.data(),
                                       scene.emptyMesh ? 0 : static_cast<unsigned>(shadowMesh.size()), scene.shadows, textured),
                "apply native point lighting and geometry shadows");
    if (scene.hud)
    {
        state = defaults(width, height);
        state.scissorTest = true;
        state.scissor[0] = width / 4;
        state.scissor[1] = height / 8;
        state.scissor[2] = width / 2;
        state.scissor[3] = height / 8;
        triangle(state, 1.f, 1.f, 1.f);
        state.scissor[1] += height / 8;
        triangle(state, 1.f, 0.f, 1.f);
    }
}

std::vector<unsigned char> lightingImage(int width, int height)
{
    std::vector<unsigned char> image(static_cast<size_t>(width) * height * 4);
    require(vulkanReadPixels(0, 0, width, height, image.data()), "read lighting comparison image");
    return image;
}

void lightingWriteImage(char const *label, int width, int height, std::vector<unsigned char> const &image)
{
    char const *directory = std::getenv("NBLOOD_LIGHTING_TEST_OUTPUT");
    if (!directory || !*directory) return;
    std::string const path = std::string(directory) + "/" + label + ".ppm";
    FILE *file = std::fopen(path.c_str(), "wb");
    require(file != nullptr, "open lighting evidence image in the supplied existing directory");
    std::fprintf(file, "P6\n%d %d\n255\n", width, height);
    for (int y = height - 1; y >= 0; --y)
        for (int x = 0; x < width; ++x)
            require(std::fwrite(&image[(size_t(y) * width + x) * 4], 1, 3, file) == 3,
                    "write lighting evidence pixels");
    require(std::fclose(file) == 0, "close lighting evidence image");
}

void lightingMaterialChecks(int width, int height)
{
    uint8_t const art[] = {64, 0, 0, 255, 192, 0, 0, 255};
    uint8_t const unshaded[] = {16, 240, 64, 255, 80, 24, 248, 255};
    uint8_t const dark[] = {0, 0, 0, 255, 0, 0, 0, 255};
    uint8_t palswap[256 * 2 * 4] = {};
    uint8_t palette[256 * 4] = {};
    // Both texels map to black at shade one and to distinct palette entries
    // at shade zero. The offsets differ from the original indices in the art.
    palswap[64 * 4] = 19;
    palswap[192 * 4] = 93;
    std::copy(unshaded, unshaded + 3, palette + 19 * 4);
    std::copy(unshaded + 4, unshaded + 7, palette + 93 * 4);
    vulkanUploadTexture(kLightingArt, 0, 1, 2, art);
    vulkanUploadTexture(kLightingPalswap, 0, 256, 2, palswap);
    vulkanUploadTexture(kLightingPalette, 0, 256, 1, palette);
    vulkanUploadTexture(kLightingDarkArt, 0, 2, 1, dark);
    vulkanUploadTexture(kLightingUnshadedArt, 0, 2, 1, unshaded);

    size_t const row = size_t(height / 2) * width;
    size_t const left = (row + width * 9 / 32) * 4;
    size_t const right = (row + width * 9 / 16) * 4;
    size_t const distant = (row + width * 15 / 16) * 4;
    for (auto material : { LightingMaterial::Indexed, LightingMaterial::Legacy })
    {
        LightingScene scene;
        scene.material = material;
        scene.lightRadius = 5.f;
        scene.apply = false;
        lightingFrame(width, height, scene);
        auto const unlit = lightingImage(width, height);
        scene.apply = true;
        scene.shadows = false;
        lightingFrame(width, height, scene);
        auto const lit = lightingImage(width, height);
        scene.shadows = true;
        lightingFrame(width, height, scene);
        auto const shadowed = lightingImage(width, height);

        if (width == 160)
        {
            lightingWriteImage(material == LightingMaterial::Indexed ? "indexed-lit" : "legacy-lit", width, height, lit);
            lightingWriteImage(material == LightingMaterial::Indexed ? "indexed-shadowed" : "legacy-shadowed", width, height, shadowed);
        }

        for (size_t const pixel : { left, right, distant })
        {
            require(unlit[pixel] == 0 && unlit[pixel + 1] == 0 && unlit[pixel + 2] == 0,
                    "shaded textured receiver starts black");
            require(lit[pixel + 3] == unlit[pixel + 3], "material lighting preserves alpha");
        }
        require(lit[left + 1] >= 5 && lit[left + 1] > lit[left] && lit[left + 1] > lit[left + 2],
                "the light reveals the green texel on the shaded receiver");
        require(lit[right + 2] >= 5 && lit[right + 2] > lit[right] && lit[right + 2] > lit[right + 1],
                "the light reveals the blue texel on the shaded receiver");
        require(std::equal(unlit.begin() + right, unlit.begin() + right + 4, shadowed.begin() + right),
                "a shadow hides the shaded receiver's material under the light");
        require(std::equal(unlit.begin() + distant, unlit.begin() + distant + 4, lit.begin() + distant),
                "material color is not revealed outside the light radius");
    }
    for (auto texture : { kLightingArt, kLightingPalswap, kLightingPalette, kLightingDarkArt, kLightingUnshadedArt })
        vulkanDeleteTexture(texture);
}

void lightingSceneChecks(int width, int height)
{
    auto capture = [width, height](LightingScene const &scene)
    {
        lightingFrame(width, height, scene);
        return lightingImage(width, height);
    };
    LightingScene scene;
    scene.apply = false;
    auto const unlit = capture(scene);
    scene.apply = true;
    scene.shadows = false;
    auto const lit = capture(scene);
    scene.shadows = true;
    auto const shadowed = capture(scene);
    unsigned brightened = 0, blocked = 0, unaffected = 0;
    for (size_t i = 0; i < unlit.size(); i += 4)
    {
        require(lit[i + 3] == unlit[i + 3] && shadowed[i + 3] == unlit[i + 3],
                "lighting and shadows preserve destination alpha");
        for (unsigned c = 0; c < 3; ++c)
        {
            require(lit[i + c] + 1 >= unlit[i + c], "point lighting never darkens the base material");
            require(shadowed[i + c] <= lit[i + c] + 1, "shadows only reduce the added light");
            require(shadowed[i + c] + 1 >= unlit[i + c], "shadows preserve the base material lighting");
        }
        if (lit[i] >= unlit[i] + 3) ++brightened;
        if (shadowed[i] + 3 <= lit[i]) ++blocked;
        if (lit[i] >= unlit[i] + 3 && std::abs(int(lit[i]) - int(shadowed[i])) <= 1) ++unaffected;
    }
    require(brightened > unsigned(width * height / 20), "point light visibly illuminates the receiver");
    require(blocked > unsigned(width * height / 400), "geometry blocks point light on visible receiver pixels");
    require(unaffected > unsigned(width * height / 20), "unblocked receiver retains its point lighting");
    std::printf("PASS: lighting %dx%d: %u illuminated, %u shadowed, %u unblocked pixels\n",
                width, height, brightened, blocked, unaffected);
    if (width == 160)
    {
        lightingWriteImage("unlit", width, height, unlit);
        lightingWriteImage("lit", width, height, lit);
        lightingWriteImage("shadowed", width, height, shadowed);
    }

    LightingScene darkScene;
    darkScene.darkSurfaces = true;
    darkScene.lightRadius = 5.f;
    darkScene.apply = false;
    auto const darkUnlit = capture(darkScene);
    darkScene.apply = true;
    darkScene.shadows = false;
    auto const darkLit = capture(darkScene);
    darkScene.shadows = true;
    auto const darkShadowed = capture(darkScene);

    // At the center row the caster shadows the center of the receiver and the
    // far right is out of range. The receiver is also visible left of the caster.
    size_t const row = size_t(height / 2) * width;
    size_t const center = (row + width / 2) * 4;
    size_t const distant = (row + 15 * width / 16) * 4;
    for (size_t const pixel : { center, distant })
        require(darkUnlit[pixel] == 0 && darkUnlit[pixel + 1] == 0 && darkUnlit[pixel + 2] == 0,
                "the dark receiver starts black");
    require(darkLit[center] >= 8 && darkLit[center] > darkLit[center + 1] && darkLit[center + 1] > darkLit[center + 2],
            "a colored point light visibly illuminates a black receiver");
    require(std::equal(darkUnlit.begin() + center, darkUnlit.begin() + center + 4, darkShadowed.begin() + center),
            "geometry shadows keep the blocked part of the black receiver dark");
    require(std::equal(darkUnlit.begin() + distant, darkUnlit.begin() + distant + 4, darkLit.begin() + distant),
            "the black receiver remains dark outside the light radius");
    unsigned unblockedDarkPixels = 0;
    for (int y = height * 3 / 8; y < height * 5 / 8; ++y)
        for (int x = width / 8; x < width * 3 / 8; ++x)
        {
            size_t const pixel = (size_t(y) * width + x) * 4;
            if (darkUnlit[pixel] == 0 && darkShadowed[pixel] >= 6 && darkShadowed[pixel] + 2 >= darkLit[pixel])
                ++unblockedDarkPixels;
        }
    require(unblockedDarkPixels > unsigned(width * height / 400),
            "the unblocked black receiver remains lit with shadows enabled");

    lightingMaterialChecks(width, height);

    scene.movedLight = true;
    auto const moved = capture(scene);
    unsigned movedPixels = 0;
    for (size_t i = 0; i < moved.size(); i += 4)
        if (std::abs(int(moved[i]) - int(shadowed[i])) >= 3) ++movedPixels;
    require(movedPixels > unsigned(width * height / 20), "moving the point light updates illumination and shadows");
    scene = LightingScene();
    scene.shadows = false;
    require(capture(scene) == lit, "disabling shadows removes the previous shadow atlas exactly");
    scene.shadows = true;
    scene.emptyMesh = true;
    require(capture(scene) == lit, "an empty caster mesh does not reuse stale shadows");
    scene = LightingScene();
    scene.apply = false;
    require(capture(scene) == unlit, "disabling lighting restores exact original pixels after prior use");
    scene.apply = true;
    scene.zeroLights = true;
    require(capture(scene) == unlit, "zero lights is an exact bypass after prior use");
    scene.zeroLights = false;
    scene.zeroColor = true;
    require(capture(scene) == unlit, "zero-intensity light leaves the base material unchanged");
    scene.zeroColor = false;
    scene.eligible = false;
    require(capture(scene) == unlit, "stencil-ineligible content receives no point lighting or shadows");

    scene = LightingScene();
    scene.translatedWorld = true;
    auto const translated = capture(scene);
    unsigned translatedChanges = 0, translationError = 0;
    for (size_t i = 0; i < translated.size(); ++i)
    {
        unsigned const error = unsigned(std::abs(int(translated[i]) - int(shadowed[i])));
        translationError += error;
        if (error > 1) ++translatedChanges;
    }
    std::printf("Lighting world translation: %u changed channels, aggregate error %u\n",
                translatedChanges, translationError);
    // Translating a shadow edge across floating-point coordinates can select
    // an adjacent PCF texel. Bound that small edge variation, while rejecting a
    // misplaced light or a camera/world reconstruction mismatch.
    require(translatedChanges < translated.size() / 200 && translationError < translated.size() / 20,
            "camera, light and shadow mesh world translation preserves the rendered scene");

    scene = LightingScene();
    scene.offscreen = true;
    scene.shadows = false;
    auto const offscreenLit = capture(scene);
    scene.shadows = true;
    auto const offscreenShadow = capture(scene);
    unsigned offscreenBlocked = 0;
    for (size_t i = 0; i < offscreenLit.size(); i += 4)
        if (offscreenShadow[i] + 2 <= offscreenLit[i]) ++offscreenBlocked;
    require(offscreenBlocked > unsigned(width * height / 200),
            "a caster wholly outside the camera frustum shadows the visible receiver");
    if (width == 160)
    {
        lightingWriteImage("offscreen-lit", width, height, offscreenLit);
        lightingWriteImage("offscreen-shadowed", width, height, offscreenShadow);
    }

    scene = LightingScene();
    scene.hud = true;
    scene.apply = false;
    auto const hudOff = capture(scene);
    scene.apply = true;
    auto const hudOn = capture(scene);
    for (int y = height / 8; y < (height / 8) * 3; ++y)
        for (int x = width / 4; x < width * 3 / 4; ++x)
            for (unsigned c = 0; c < 4; ++c)
                require(hudOn[(size_t(y) * width + x) * 4 + c] == hudOff[(size_t(y) * width + x) * 4 + c],
                        "HUD drawn after lighting remains byte-for-byte unchanged");
    scene = LightingScene();
    scene.inset = true;
    scene.apply = false;
    auto const insetOff = capture(scene);
    scene.apply = true;
    auto const insetOn = capture(scene);
    unsigned insetChanges = 0;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
        {
            size_t const offset = (size_t(y) * width + x) * 4;
            bool const outside = x < width / 8 || x >= width / 8 + width * 3 / 4 ||
                                 y < height / 8 || y >= height / 8 + height * 3 / 4;
            for (unsigned c = 0; c < 4; ++c)
                if (outside)
                    require(insetOn[offset + c] == insetOff[offset + c], "lighting respects the supplied world viewport");
            if (!outside && insetOn[offset] >= insetOff[offset] + 3) ++insetChanges;
        }
    require(insetChanges > unsigned(width * height / 40), "offset viewport still receives point lighting");
    std::puts("PASS: lighting motion, shadow bypass, offscreen caster, world transform, alpha, mask, HUD and viewport");
}

void realtimeLighting(SDL_Window *window)
{
    for (char const *slots : { "1", "2", "3" })
    {
        require(SDL_setenv("NBLOOD_VULKAN_FRAMES_IN_FLIGHT", slots, 1) == 0, "configure lighting submission slots");
        require(SDL_setenv("NBLOOD_VULKAN_WORKERS", slots, 1) == 0, "configure lighting recording workers");
        SDL_SetWindowSize(window, 160, 120);
        SDL_PumpEvents();
        require(vulkanCreate(window, 160, 120, 0), "create lighting renderer");
        require(SDL_GL_GetCurrentContext() == nullptr, "native lighting uses no OpenGL context");
        lightingSceneChecks(160, 120);
        LightingScene scene;
        scene.hud = true;
        lightingFrame(160, 120, scene);
        auto const expected = lightingImage(160, 120);
        VulkanSubmissionStats before = {}, after = {};
        vulkanGetSubmissionStats(&before);
        for (unsigned frame = 0; frame < 12; ++frame)
        {
            // Alternate the light so resources copied into a pending frame
            // cannot silently be overwritten by the next frame's uniforms.
            scene.movedLight = (frame & 1) == 0;
            lightingFrame(160, 120, scene);
            require(vulkanPresent(), "present lighting frames without CPU readback or Finish");
        }
        vulkanGetSubmissionStats(&after);
        require(before.queueIdleWaits == after.queueIdleWaits && before.deviceIdleWaits == after.deviceIdleWaits,
                "steady-state lighting does not idle the queue or device");
        require(lightingImage(160, 120) == expected, "lighting results remain exact across queued light changes");
        SDL_SetWindowSize(window, 240, 180);
        SDL_PumpEvents();
        require(vulkanResize(240, 180), "recreate lighting targets after resize");
        lightingSceneChecks(240, 180);
        require(vulkanPresent(), "present resized lighting targets");
        vulkanDestroy();
        std::printf("PASS: native lighting with %s submission slots, queued frames, resize and teardown\n", slots);
    }
}

void automaticWorkers(SDL_Window *window)
{
    auto beginOverlapCheck = [](unsigned workers) {
#ifdef VULKAN_BACKEND_TEST_DISPATCH
        recordingGateArrived.store(0);
        recordingGateTimedOut.store(false);
        recordingGateExpected.store(workers);
#else
        (void)workers;
#endif
    };
    auto endOverlapCheck = [] {
#ifdef VULKAN_BACKEND_TEST_DISPATCH
        unsigned const expected = recordingGateExpected.exchange(0);
        require(!recordingGateTimedOut.load() && (expected < 2 || recordingGateArrived.load() >= expected),
                "all requested recording threads enter command recording concurrently");
#endif
    };
    require(SDL_setenv("NBLOOD_VULKAN_WORKERS", "0", 1) == 0, "configure automatic recording workers");
    unsigned const cores = vulkanAvailableRecordingCores();
    require(cores >= 1, "automatic CPU detection always provides at least one core");
    require(vulkanCreate(window, 96, 96, 0), "create renderer with automatic worker count");
    VulkanDrawState state = defaults(96, 96);
    triangle(state, 0.f, 1.f, 0.f);
    pixel("automatic worker count renders correctly", 0, 255, 0);
    VulkanRecordingStats stats = {};
    vulkanGetRecordingStats(&stats);
    unsigned const expectedWorkers = recordingWorkerLimit(cores);
    require(stats.workerCount == expectedWorkers, "automatic count includes the caller plus at most four background threads");
    require(stats.backgroundWorkerCount == expectedWorkers - 1, "automatic background capacity reserves one caller slot");
    require(stats.startedWorkers == 1 && stats.startedBackgroundWorkers == 0,
            "one draw uses the caller without creating background threads");
    require(stats.workerThreadIds.size() == 1 && stats.workerThreadIds[0] == static_cast<uint64_t>(SDL_ThreadID()),
            "one draw records on the calling thread even when parallel recording is configured");
    for (unsigned draw = 0; draw < 32; ++draw) triangle(state, 0.f, 1.f, 0.f);
    pixel("small draw batch remains on the caller", 0, 255, 0);
    vulkanGetRecordingStats(&stats);
    require(stats.startedWorkers == 1 && stats.startedBackgroundWorkers == 0 && stats.callerParallelBatches == 0,
            "a small batch neither creates nor dispatches background recording threads");
    std::printf("PASS: %u available cores select %u total recorders; small batches use only the caller\n",
                cores, stats.workerCount);
    beginOverlapCheck(expectedWorkers);
    for (unsigned draw = 0; draw < 512; ++draw) triangle(state, 0.f, 1.f, 0.f);
    pixel("automatic caller and background recording", 0, 255, 0);
    endOverlapCheck();
    checkRecordingWorkers(expectedWorkers);
    vulkanDestroy();
    require(SDL_setenv("NBLOOD_VULKAN_WORKERS", "999", 1) == 0, "request worker count above allowed limit");
    require(vulkanCreate(window, 96, 96, 0), "create renderer with oversized worker request");
    triangle(state, 0.f, 1.f, 0.f);
    pixel("clamped worker override renders correctly", 0, 255, 0);
    vulkanGetRecordingStats(&stats);
    require(stats.workerCount == expectedWorkers, "explicit worker count cannot exceed automatic limit");
    vulkanDestroy();
    require(SDL_setenv("NBLOOD_VULKAN_WORKERS", "0", 1) == 0, "restore automatic worker selection");

#ifdef __linux__
    // Exercise real affinity masks for one, two and three CPUs. Background
    // threads inherit each mask; restore the original after every renderer.
    cpu_set_t original;
    if (sched_getaffinity(0, sizeof(original), &original) != 0)
    {
        std::perror("SKIP: cannot read affinity for automatic recording policy tests");
        return;
    }
    for (unsigned available = 1; available <= 3; ++available)
    {
        cpu_set_t selected;
        CPU_ZERO(&selected);
        unsigned count = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && count < available; ++cpu)
            if (CPU_ISSET(cpu, &original))
            {
                CPU_SET(cpu, &selected);
                ++count;
            }
        if (count != available)
        {
            std::printf("SKIP: %u-core automatic recording test needs more available CPUs\n", available);
            continue;
        }
        if (sched_setaffinity(0, sizeof(selected), &selected) != 0)
        {
            std::perror("SKIP: cannot restrict affinity for automatic recording policy test");
            continue;
        }
        require(vulkanAvailableRecordingCores() == available, "automatic CPU detection respects test affinity");
        require(vulkanCreate(window, 96, 96, 0), "create automatic renderer on restricted available cores");
        beginOverlapCheck(available);
        for (unsigned draw = 0; draw < 512; ++draw) triangle(state, 1.f, 0.f, 0.f);
        pixel("restricted-core automatic recording", 255, 0, 0);
        endOverlapCheck();
        checkRecordingWorkers(available);
        vulkanDestroy();
        require(sched_setaffinity(0, sizeof(original), &original) == 0, "restore affinity after CPU policy test");
        std::printf("PASS: %u available cores select caller + %u background recorders\n", available, available - 1);
    }
#endif
}

void workerFailures(SDL_Window *window)
{
#ifdef VULKAN_BACKEND_TEST_DISPATCH
    if (recordingWorkerLimit(vulkanAvailableRecordingCores()) < 2)
    {
        std::puts("SKIP: concurrent recording error injection needs at least two available CPU cores");
        return;
    }
    require(SDL_setenv("NBLOOD_VULKAN_WORKERS", "5", 1) == 0, "configure workers for injected Vulkan failures");
    for (unsigned failure = 1; failure <= 3; ++failure)
    {
        require(vulkanCreate(window, 96, 96, 0), "create backend before injected worker failure");
        failureCaller.store(static_cast<uint64_t>(SDL_ThreadID()));
        failureObserved.store(false);
        backgroundGateReached.store(0);
        backgroundGateHeld.store(0);
        releaseBackgroundGate.store(false);
        injectedFailure.store(failure);
        char const *failureLabel = failure == 1 ? "background secondary command buffer begin" :
                                   failure == 2 ? "background descriptor allocation" :
                                                  "caller secondary begin while a background recorder is active";
        std::printf("Checking %s failure (one Vulkan failure diagnostic is expected)\n", failureLabel);
        VulkanDrawState const state = defaults(96, 96);
        for (unsigned draw = 0; draw < 512; ++draw) triangle(state, 1.f, 0.f, 0.f);
        vulkanFinish();
        require(failureObserved.load(), "injected Vulkan failure occurred on its intended recording thread");
        VulkanRecordingStats stats = {};
        vulkanGetRecordingStats(&stats);
        require(!stats.workerDraws.empty(), "failed recording batch still publishes completed work diagnostics");
        if (failure == 3)
        {
            require(backgroundGateReached.load() > 0 && backgroundGateHeld.load() == 0,
                    "background recording began before caller failure and resumed afterward");
            uint64_t backgroundDraws = 0;
            for (size_t i = 1; i < stats.workerDraws.size(); ++i) backgroundDraws += stats.workerDraws[i];
            require(backgroundDraws > 0 && stats.callerParallelBatches > 0,
                    "caller failure waits for concurrently recording background jobs to finish");
        }
        else
            require(stats.workerDraws[0] > 0, "caller finishes its recording work before a background failure is published");
        require(vulkanActive(), "worker failure preserves native window ownership");
        require(!vulkanPresent(), "worker failure reaches the presentation caller");
        vulkanDestroy();
        require(!vulkanActive(), "worker failure teardown joins workers and releases ownership");
        require(vulkanCreate(window, 96, 96, 0), "recreate backend after worker failure");
        triangle(state, 0.f, 1.f, 0.f);
        pixel("rendering recovers after an injected worker failure", 0, 255, 0);
        require(vulkanPresent(), "presentation recovers after an injected worker failure");
        vulkanDestroy();
    }
#else
    (void)window;
    std::puts("SKIP: worker Vulkan failure injection requires the test dispatch wrappers");
#endif
}

void submissionFailures(SDL_Window *window)
{
#ifdef VULKAN_BACKEND_TEST_DISPATCH
    for (unsigned failure = 1; failure <= 4; ++failure)
    {
        require(vulkanCreate(window, 96, 96, 0), "create renderer before injected submission/acquire/present result");
        VulkanDrawState const state = defaults(96, 96);
        for (unsigned frame = 0; frame < 4; ++frame)
        {
            triangle(state, 1.f, 0.f, 0.f);
            require(vulkanPresent(), "queue frames before injected submission/acquire/present result");
        }
        char const *label = failure == 1 ? "queue submit failure" : failure == 2 ? "image acquire failure" :
                            failure == 3 ? "out-of-date image acquire" : "suboptimal presentation";
        std::printf("Checking %s with earlier submitted frames\n", label);
        submissionFailureObserved.store(false);
        injectedSubmissionFailure.store(failure);
        triangle(state, 0.f, 0.f, 1.f);
        bool const presented = vulkanPresent();
        require(submissionFailureObserved.load(), "requested Vulkan submission/presentation result was injected");
        require(vulkanActive(), "submission or presentation failure retains native ownership");
        if (failure <= 2)
        {
            require(!presented, "submit/acquire error propagates to the caller");
            // A reset fence for a submission that failed must never be waited
            // as though GPU work would eventually signal it.
            vulkanDestroy();
            require(vulkanCreate(window, 96, 96, 0), "recreate backend after submission/acquire failure");
        }
        else
            require(presented, "out-of-date/suboptimal swapchain result is recovered");
        triangle(state, 0.f, 1.f, 0.f);
        pixel("rendering after injected submission/presentation result", 0, 255, 0);
        require(vulkanPresent(), "presentation recovers after injected submission/presentation result");
        vulkanDestroy();
    }
#else
    (void)window;
    std::puts("SKIP: submission/acquire/present result injection requires test dispatch wrappers");
#endif
}

void scaledPresentation(SDL_Window *window)
{
#ifdef VULKAN_BACKEND_TEST_DISPATCH
    SDL_SetWindowSize(window, 96, 96);
    SDL_PumpEvents();
    require(vulkanCreate(window, 96, 96, 0, 36, 48, 72, 96), "create a Vulkan render target with a presentation aspect ratio");

    auto verifyFrame = [](int width, int height, int offsetX, int offsetY) {
        VulkanDrawState const state = defaults(width, height);
        float const green[] = { 0.f, 1.f, 0.f, 1.f };
        vulkanClear(GL_COLOR_BUFFER_BIT, green, 1.f, 0, state);
        pixel("scaled render target reaches its last pixel", 0, 255, 0, width - 1, height - 1);
        uint8_t outside[4];
        require(vulkanReadPixels(width, height - 1, 1, 1, outside) && outside[3] == 0,
                "readback ends at the internal render extent");

        lastPresentBlit = {};
        lastPresentDestination = lastClearedColorImage = VK_NULL_HANDLE;
        require(vulkanPresent(), "present the scaled render target");
        require(lastPresentBlit.srcOffsets[1].x == width && lastPresentBlit.srcOffsets[1].y == height,
                "presentation samples the entire internal render target");
        require(lastPresentBlit.dstOffsets[0].x == offsetX && lastPresentBlit.dstOffsets[0].y == offsetY &&
                lastPresentBlit.dstOffsets[1].x == 96 - offsetX && lastPresentBlit.dstOffsets[1].y == 96 - offsetY,
                "presentation is centered within the unchanged swapchain extent");
        require(lastPresentFilter == VK_FILTER_NEAREST, "presentation uses nearest-neighbor scaling");
        if (offsetX || offsetY)
            require(lastPresentDestination && lastClearedColorImage == lastPresentDestination &&
                    lastClearColor.float32[0] == 0.f && lastClearColor.float32[1] == 0.f &&
                    lastClearColor.float32[2] == 0.f && lastClearColor.float32[3] == 1.f,
                    "presentation clears the bars to opaque black");
        else
            require(lastClearedColorImage != lastPresentDestination, "full-extent presentation skips clearing the output");
    };

    verifyFrame(36, 48, 12, 0);
    require(vulkanResize(96, 96, 32, 32), "change render resolution without resizing the output");
    verifyFrame(32, 32, 0, 0);
    vulkanSetVsync(1);
    verifyFrame(32, 32, 0, 0);
    submissionFailureObserved.store(false);
    injectedSubmissionFailure.store(3);
    require(vulkanPresent(), "recover an out-of-date swapchain while scaled");
    require(submissionFailureObserved.load(), "inject the out-of-date swapchain result");
    verifyFrame(32, 32, 0, 0);
    require(vulkanResize(96, 96, 23, 32, 72, 96), "present using a portrait aspect ratio");
    verifyFrame(23, 32, 12, 0);
    require(vulkanResize(96, 96, 23, 32, 96, 72), "change the aspect ratio without resizing the targets");
    verifyFrame(23, 32, 0, 12);
    require(vulkanResize(96, 96, 23, 32, 96, 96), "present using the same aspect ratio as the output");
    verifyFrame(23, 32, 0, 0);
    require(vulkanResize(96, 96), "restore a full-resolution render target");
    verifyFrame(96, 96, 0, 0);
    vulkanDestroy();
#else
    (void)window;
#endif
}

void teardownIdleFailure(SDL_Window *window)
{
#ifdef VULKAN_BACKEND_TEST_DISPATCH
    require(vulkanCreate(window, 96, 96, 0), "create renderer before injected teardown idle failure");
    VulkanDrawState const state = defaults(96, 96);
    for (unsigned frame = 0; frame < 4; ++frame)
    {
        for (unsigned draw = 0; draw < 96; ++draw) triangle(state, 1.f, 0.f, 0.f);
        require(vulkanPresent(), "submit frames before teardown idle failure");
    }
    fenceAudit = FenceAudit();
    fenceAudit.enabled = true;
    submissionFailureObserved.store(false);
    injectedSubmissionFailure.store(5);
    std::puts("Checking teardown device-idle OOM with a real queue-idle fallback");
    vulkanDestroy();
    fenceAudit.enabled = false;
    require(submissionFailureObserved.load(), "teardown device-idle OOM was injected");
    require(fenceAudit.deviceIdles == 1 && fenceAudit.queueIdles == 1,
            "failed device-idle wait falls back to exactly one real queue-idle wait");
    require(!vulkanActive(), "completed fallback permits safe renderer teardown");
    require(vulkanCreate(window, 96, 96, 0), "recreate renderer after teardown idle fallback");
    triangle(state, 1.f, 0.f, 1.f);
    pixel("rendering recovers after teardown idle fallback", 255, 0, 255);
    require(vulkanPresent(), "presentation recovers after teardown idle fallback");
    vulkanDestroy();
#else
    (void)window;
    std::puts("SKIP: teardown idle failure injection requires test dispatch wrappers");
#endif
}
} // namespace

int main(int argc, char **argv)
{
    bool const missingLoader = argc == 2 && std::strcmp(argv[1], "--missing-loader") == 0;
    bool const teardownOnly = argc == 2 && std::strcmp(argv[1], "--teardown-idle-only") == 0;
    bool const ambientOnly = argc == 2 && std::strcmp(argv[1], "--ambient-occlusion-only") == 0;
    bool const lightingOnly = argc == 2 && std::strcmp(argv[1], "--realtime-lighting-only") == 0;
    if (argc > 1 && !teardownOnly && !ambientOnly && !lightingOnly && !missingLoader)
    {
        std::fprintf(stderr, "Usage: %s [--teardown-idle-only|--ambient-occlusion-only|--realtime-lighting-only|--missing-loader]\n", argv[0]);
        return 2;
    }
    if (SDL_Init(SDL_INIT_VIDEO))
    {
        std::fprintf(stderr, "SDL video initialization failed: %s\n", SDL_GetError());
        return 1;
    }
    if (missingLoader)
    {
        require(SDL_setenv("SDL_VULKAN_LIBRARY", "/netblood-test/nonexistent-vulkan-runtime", 1) == 0, "configure missing Vulkan loader");
        require(!vulkanSupported(), "missing loader disables Vulkan without preventing startup");
        SDL_Window *fallback = SDL_CreateWindow("Software renderer remains available", 0, 0, 64, 64, SDL_WINDOW_HIDDEN);
        require(fallback != nullptr, "create software window without a Vulkan runtime");
        require(!vulkanCreate(fallback, 64, 64, 0), "missing loader fails renderer initialization safely");
        require(!vulkanActive(), "failed Vulkan initialization has no active renderer");
        vulkanDestroy();
        SDL_DestroyWindow(fallback);
        SDL_Quit();
        std::puts("PASS: missing Vulkan runtime, graceful renderer failure and software window availability");
        return 0;
    }
    SDL_Window *window = SDL_CreateWindow("Native Vulkan regression tests", SDL_WINDOWPOS_UNDEFINED,
                                          SDL_WINDOWPOS_UNDEFINED, 64, 64,
                                          SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
    if (!window)
    {
        std::fprintf(stderr, "SDL Vulkan window creation failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    if (teardownOnly)
    {
        SDL_SetWindowSize(window, 96, 96);
        SDL_PumpEvents();
        teardownIdleFailure(window);
        SDL_DestroyWindow(window);
        SDL_Quit();
        std::puts("PASS: targeted Vulkan teardown idle failure check");
        return 0;
    }
    if (ambientOnly)
    {
        ambientOcclusion(window);
        SDL_DestroyWindow(window);
        SDL_Quit();
        std::puts("PASS: targeted native Vulkan ambient occlusion checks");
        return 0;
    }
    if (lightingOnly)
    {
        realtimeLighting(window);
        SDL_DestroyWindow(window);
        SDL_Quit();
        std::puts("PASS: targeted native Vulkan point lighting and shadow checks");
        return 0;
    }
    dispatchFailures(window);
    require(SDL_setenv("NBLOOD_VULKAN_WORKERS", "1", 1) == 0, "configure synchronous recording reference");
    require(SDL_setenv("NBLOOD_VULKAN_FRAMES_IN_FLIGHT", "1", 1) == 0, "configure one-slot submission reference");
    std::puts("Testing one synchronous recorder and one submission slot");
    run(window, 1);
    recordReference = false;
    require(SDL_setenv("NBLOOD_VULKAN_WORKERS", "5", 1) == 0, "configure caller plus parallel recording workers");
    SDL_SetWindowSize(window, 64, 64);
    SDL_PumpEvents();
    unsigned const parallelWorkers = recordingWorkerLimit(vulkanAvailableRecordingCores());
    std::printf("Testing %u recording workers\n", parallelWorkers);
    if (parallelWorkers < 2)
        std::puts("SKIP: recording overlap requires at least two available CPU cores");
    run(window, parallelWorkers);
    require(comparisonIndex == referenceImages.size(), "every reference image was compared");
    unsigned const slotConfigurations[] = { 3, 2 };
    for (unsigned slots : slotConfigurations)
    {
        comparisonIndex = 0;
        expectedFramesInFlight = slots;
        if (slots == 3)
            require(SDL_setenv("NBLOOD_VULKAN_FRAMES_IN_FLIGHT", "3", 1) == 0, "configure three submission slots");
        else
        {
#ifdef _WIN32
            require(_putenv_s("NBLOOD_VULKAN_FRAMES_IN_FLIGHT", "") == 0, "select default submission slot count");
#else
            require(unsetenv("NBLOOD_VULKAN_FRAMES_IN_FLIGHT") == 0, "select default submission slot count");
#endif
        }
        SDL_SetWindowSize(window, 64, 64);
        SDL_PumpEvents();
        std::printf("Testing parallel recording with %u fence-protected submission slots%s\n",
                    slots, slots == 2 ? " (default)" : "");
        run(window, parallelWorkers);
        require(comparisonIndex == referenceImages.size(), "every image matches the one-slot reference across slot counts");
    }
    automaticWorkers(window);
    workerFailures(window);
    submissionFailures(window);
    scaledPresentation(window);
    teardownIdleFailure(window);
    ambientOcclusion(window);
    realtimeLighting(window);
    SDL_DestroyWindow(window);
    SDL_Quit();
    std::puts("PASS: all native Vulkan backend regression checks");
    return 0;
}
