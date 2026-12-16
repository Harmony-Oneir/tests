/*
 * Copyright (c) 2026 Harmony-Oneir
 *
 * vk_partial_probe — проверка Vulkan-пути RS на oneir без самого RS.
 *
 * Повторяет то, что делает render_service с буферами экрана:
 *   - буферы OH_NativeBuffer (как очереди ScreenNode / FrameBuffer), импорт в Vulkan
 *     через VkImportNativeBufferInfoOHOS, изображение с VK_IMAGE_TILING_OPTIMAL
 *     (native_buffer_utils.cpp: CreateVkImage / AllocateDeviceMemory);
 *   - acquire fence кадра через vkQueueSignalReleaseImageOHOS
 *     (rs_surface_ohos_vulkan.cpp: FlushFrame).
 *
 * Тест 1 «fence»: тяжёлая GPU-работа в буфер, затем vkQueueSignalReleaseImageOHOS.
 *   Если fence сработал сразу, а GPU ещё занят, acquire fence RS ничего не защищает:
 *   на экран может уйти недорисованный кадр.
 *
 * Тест 2 «partial»: 4 буфера «ScreenNode» рисуются по кругу частичной перерисовкой
 *   (render pass LOAD/STORE, renderArea = область изменений за 5 кадров, как у RS при
 *   возрасте буфера 4), курсор 64x64 ходит по кругу. Второй «поток» (другая очередь)
 *   каждый кадр заново импортирует буфер (как CompThread в Redraw: create vkImage ... с
 *   UNDEFINED) и копирует его в один из 3 буферов «FrameBuffer». В конце содержимое
 *   буферов проверяется: вне последнего прямоугольника курсора должен остаться фон.
 *   Любые изменённые пиксели вне области отрисовки — порча на уровне драйвера.
 *
 * Запуск: vk_partial_probe [кадров=2000] [пауза_мкс=0] [same — обе работы в одной очереди]
 */

#define VK_USE_PLATFORM_OHOS 1
#include <vulkan/vulkan.h>
#include "native_buffer.h"

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>

namespace {

#define CHECK(expr)                                                                        \
    do {                                                                                   \
        VkResult r_ = (expr);                                                              \
        if (r_ != VK_SUCCESS) {                                                            \
            fprintf(stderr, "ОШИБКА %s:%d: %s -> %d\n", __FILE__, __LINE__, #expr, (int)r_); \
            exit(2);                                                                       \
        }                                                                                  \
    } while (0)

constexpr uint32_t W = 1920;
constexpr uint32_t H = 1080;
constexpr int32_t OHOS_PIXEL_FMT_RGBA_8888 = 12;  // GraphicPixelFormat, как у FrameBuffer RS
constexpr uint32_t SCREEN_BUFS = 4;               // RSScreenRenderNodeDrawable::BUFFER_SIZE
constexpr uint32_t FB_BUFS = 3;                   // очередь FrameBuffer RS
constexpr int32_t CURSOR = 64;

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point t0)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

uint32_t Pack(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    return uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(a) << 24);
}

VkClearColorValue ToClear(uint32_t c)
{
    VkClearColorValue v {};
    v.float32[0] = float(c & 0xff) / 255.f;
    v.float32[1] = float((c >> 8) & 0xff) / 255.f;
    v.float32[2] = float((c >> 16) & 0xff) / 255.f;
    v.float32[3] = float((c >> 24) & 0xff) / 255.f;
    return v;
}

const uint32_t COLOR_BG = Pack(0x40, 0x80, 0xC0, 0xFF);
const uint32_t COLOR_CURSOR = Pack(0xFF, 0x00, 0x00, 0xFF);
const uint32_t COLOR_FINAL = Pack(0x11, 0x22, 0x33, 0xFF);

struct Ctx {
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    uint32_t qf = 0;
    uint32_t queueCount = 1;
    VkQueue q[2] = {};
    VkCommandPool pool[2] = {};
    VkPhysicalDeviceMemoryProperties memProps {};
    PFN_vkGetNativeBufferPropertiesOHOS getNbProps = nullptr;
    PFN_vkQueueSignalReleaseImageOHOS signalRelease = nullptr;
};

struct Img {
    OH_NativeBuffer* nb = nullptr;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
};

bool HasExt(const std::vector<VkExtensionProperties>& exts, const char* name)
{
    for (const auto& e : exts) {
        if (strcmp(e.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

void InitVulkan(Ctx& c)
{
    VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "vk_partial_probe";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app;
    CHECK(vkCreateInstance(&ici, nullptr, &c.inst));

    uint32_t n = 0;
    CHECK(vkEnumeratePhysicalDevices(c.inst, &n, nullptr));
    if (n == 0) {
        fprintf(stderr, "нет Vulkan-устройств\n");
        exit(2);
    }
    std::vector<VkPhysicalDevice> pds(n);
    CHECK(vkEnumeratePhysicalDevices(c.inst, &n, pds.data()));
    c.pd = pds[0];
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(c.pd, &pp);
    printf("устройство: %s, Vulkan %u.%u.%u\n", pp.deviceName, VK_VERSION_MAJOR(pp.apiVersion),
        VK_VERSION_MINOR(pp.apiVersion), VK_VERSION_PATCH(pp.apiVersion));
    vkGetPhysicalDeviceMemoryProperties(c.pd, &c.memProps);

    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(c.pd, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(c.pd, &qn, qfs.data());
    bool found = false;
    for (uint32_t i = 0; i < qn; i++) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            c.qf = i;
            c.queueCount = std::min<uint32_t>(qfs[i].queueCount, 2);
            found = true;
            break;
        }
    }
    if (!found) {
        fprintf(stderr, "нет графической очереди\n");
        exit(2);
    }

    uint32_t en = 0;
    CHECK(vkEnumerateDeviceExtensionProperties(c.pd, nullptr, &en, nullptr));
    std::vector<VkExtensionProperties> exts(en);
    CHECK(vkEnumerateDeviceExtensionProperties(c.pd, nullptr, &en, exts.data()));
    const char* wanted[] = {
        VK_OHOS_EXTERNAL_MEMORY_EXTENSION_NAME,
        VK_OHOS_NATIVE_BUFFER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
        VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,
    };
    std::vector<const char*> enabled;
    for (const char* w : wanted) {
        bool has = HasExt(exts, w);
        printf("  расширение %-32s %s\n", w, has ? "есть" : "НЕТ");
        if (has) {
            enabled.push_back(w);
        }
    }
    if (!HasExt(exts, VK_OHOS_EXTERNAL_MEMORY_EXTENSION_NAME) ||
        !HasExt(exts, VK_OHOS_NATIVE_BUFFER_EXTENSION_NAME)) {
        fprintf(stderr, "без VK_OHOS_external_memory / VK_OHOS_native_buffer тест не имеет смысла\n");
        exit(2);
    }

    float prio[2] = { 1.f, 1.f };
    VkDeviceQueueCreateInfo qci { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = c.qf;
    qci.queueCount = c.queueCount;
    qci.pQueuePriorities = prio;
    VkDeviceCreateInfo dci { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(enabled.size());
    dci.ppEnabledExtensionNames = enabled.data();
    CHECK(vkCreateDevice(c.pd, &dci, nullptr, &c.dev));
    vkGetDeviceQueue(c.dev, c.qf, 0, &c.q[0]);
    if (c.queueCount > 1) {
        vkGetDeviceQueue(c.dev, c.qf, 1, &c.q[1]);
    } else {
        c.q[1] = c.q[0];
    }
    printf("очередей в семействе %u: %u (%s)\n", c.qf, c.queueCount,
        c.queueCount > 1 ? "рендер и копирование — разные очереди, как у RS" : "одна общая очередь");

    for (int i = 0; i < 2; i++) {
        VkCommandPoolCreateInfo pci { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = c.qf;
        CHECK(vkCreateCommandPool(c.dev, &pci, nullptr, &c.pool[i]));
    }

    c.getNbProps = reinterpret_cast<PFN_vkGetNativeBufferPropertiesOHOS>(
        vkGetDeviceProcAddr(c.dev, "vkGetNativeBufferPropertiesOHOS"));
    c.signalRelease = reinterpret_cast<PFN_vkQueueSignalReleaseImageOHOS>(
        vkGetDeviceProcAddr(c.dev, "vkQueueSignalReleaseImageOHOS"));
    if (c.getNbProps == nullptr || c.signalRelease == nullptr) {
        fprintf(stderr, "нет vkGetNativeBufferPropertiesOHOS / vkQueueSignalReleaseImageOHOS\n");
        exit(2);
    }
}

OH_NativeBuffer* AllocNativeBuffer()
{
    OH_NativeBuffer_Config cfg {};
    cfg.width = int32_t(W);
    cfg.height = int32_t(H);
    cfg.format = OHOS_PIXEL_FMT_RGBA_8888;
    cfg.usage = int32_t(NATIVEBUFFER_USAGE_CPU_READ | NATIVEBUFFER_USAGE_CPU_WRITE | NATIVEBUFFER_USAGE_MEM_DMA |
        NATIVEBUFFER_USAGE_HW_RENDER | NATIVEBUFFER_USAGE_HW_TEXTURE);
    OH_NativeBuffer* nb = OH_NativeBuffer_Alloc(&cfg);
    if (nb == nullptr) {
        fprintf(stderr, "OH_NativeBuffer_Alloc не удался\n");
        exit(2);
    }
    return nb;
}

// Импорт OH_NativeBuffer в VkImage так же, как native_buffer_utils.cpp в RS.
Img Import(Ctx& c, OH_NativeBuffer* nb)
{
    Img img;
    img.nb = nb;
    VkNativeBufferFormatPropertiesOHOS fmt { VK_STRUCTURE_TYPE_NATIVE_BUFFER_FORMAT_PROPERTIES_OHOS };
    VkNativeBufferPropertiesOHOS props { VK_STRUCTURE_TYPE_NATIVE_BUFFER_PROPERTIES_OHOS };
    props.pNext = &fmt;
    CHECK(c.getNbProps(c.dev, nb, &props));
    img.format = fmt.format;

    VkExternalFormatOHOS ef { VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_OHOS };
    ef.externalFormat = fmt.externalFormat;
    VkExternalMemoryImageCreateInfo emi { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
    emi.pNext = &ef;
    emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OH_NATIVE_BUFFER_BIT_OHOS;
    VkImageCreateInfo ci { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ci.pNext = &emi;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt.format;
    ci.extent = { W, H, 1 };
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;  // как у RS; anv_ohos делает её линейной при bind
    ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    CHECK(vkCreateImage(c.dev, &ci, nullptr, &img.image));

    uint32_t typeIndex = 0;
    while (typeIndex < 32 && !(props.memoryTypeBits & (1u << typeIndex))) {
        typeIndex++;
    }
    VkImportNativeBufferInfoOHOS imp { VK_STRUCTURE_TYPE_IMPORT_NATIVE_BUFFER_INFO_OHOS };
    imp.buffer = nb;
    VkMemoryDedicatedAllocateInfo ded { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
    ded.pNext = &imp;
    ded.image = img.image;
    VkMemoryAllocateInfo ai { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.pNext = &ded;
    ai.allocationSize = props.allocationSize;
    ai.memoryTypeIndex = typeIndex;
    CHECK(vkAllocateMemory(c.dev, &ai, nullptr, &img.mem));
    CHECK(vkBindImageMemory(c.dev, img.image, img.mem, 0));
    return img;
}

void Release(Ctx& c, Img& img)
{
    if (img.image != VK_NULL_HANDLE) {
        vkDestroyImage(c.dev, img.image, nullptr);
    }
    if (img.mem != VK_NULL_HANDLE) {
        vkFreeMemory(c.dev, img.mem, nullptr);
    }
    img.image = VK_NULL_HANDLE;
    img.mem = VK_NULL_HANDLE;
}

VkCommandBuffer BeginCmd(Ctx& c, int pool)
{
    VkCommandBufferAllocateInfo ai { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    ai.commandPool = c.pool[pool];
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(c.dev, &ai, &cmd));
    VkCommandBufferBeginInfo bi { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CHECK(vkBeginCommandBuffer(cmd, &bi));
    return cmd;
}

void Barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
    VkPipelineStageFlags srcStage, VkAccessFlags srcAccess, VkPipelineStageFlags dstStage, VkAccessFlags dstAccess)
{
    VkImageMemoryBarrier b { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void SubmitAndWait(Ctx& c, int queue, VkCommandBuffer cmd)
{
    CHECK(vkEndCommandBuffer(cmd));
    VkFenceCreateInfo fci { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence;
    CHECK(vkCreateFence(c.dev, &fci, nullptr, &fence));
    VkSubmitInfo si { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    CHECK(vkQueueSubmit(c.q[queue], 1, &si, fence));
    CHECK(vkWaitForFences(c.dev, 1, &fence, VK_TRUE, UINT64_MAX));
    vkDestroyFence(c.dev, fence, nullptr);
    vkFreeCommandBuffers(c.dev, c.pool[queue], 1, &cmd);
}

// Содержимое изображения через копирование в буфер на хосте (без отображения dma-buf в CPU).
std::vector<uint32_t> Readback(Ctx& c, VkImage image, VkImageLayout layout, VkPipelineStageFlags lastStage,
    VkAccessFlags lastAccess)
{
    const VkDeviceSize size = VkDeviceSize(W) * H * 4;
    VkBufferCreateInfo bci { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buf;
    CHECK(vkCreateBuffer(c.dev, &bci, nullptr, &buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(c.dev, buf, &req);
    uint32_t type = UINT32_MAX;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < c.memProps.memoryTypeCount; i++) {
        if ((req.memoryTypeBits & (1u << i)) && (c.memProps.memoryTypes[i].propertyFlags & want) == want) {
            type = i;
            break;
        }
    }
    if (type == UINT32_MAX) {
        fprintf(stderr, "нет памяти HOST_VISIBLE|HOST_COHERENT\n");
        exit(2);
    }
    VkMemoryAllocateInfo ai { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    VkDeviceMemory mem;
    CHECK(vkAllocateMemory(c.dev, &ai, nullptr, &mem));
    CHECK(vkBindBufferMemory(c.dev, buf, mem, 0));

    VkCommandBuffer cmd = BeginCmd(c, 0);
    Barrier(cmd, image, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, lastStage, lastAccess,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy region {};
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = { W, H, 1 };
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &region);
    Barrier(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0);
    VkBufferMemoryBarrier hb { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
    hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    hb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hb.buffer = buf;
    hb.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb, 0,
        nullptr);
    SubmitAndWait(c, 0, cmd);

    std::vector<uint32_t> out(size_t(W) * H);
    void* p = nullptr;
    CHECK(vkMapMemory(c.dev, mem, 0, size, 0, &p));
    memcpy(out.data(), p, size_t(size));
    vkUnmapMemory(c.dev, mem);
    vkDestroyBuffer(c.dev, buf, nullptr);
    vkFreeMemory(c.dev, mem, nullptr);
    return out;
}

VkSemaphore MakeSemaphore(Ctx& c)
{
    VkSemaphoreCreateInfo sci { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkSemaphore s;
    CHECK(vkCreateSemaphore(c.dev, &sci, nullptr, &s));
    return s;
}

int PollFd(int fd, int timeoutMs)
{
    struct pollfd pfd = { fd, POLLIN, 0 };
    return poll(&pfd, 1, timeoutMs);
}

// ---------------------------------------------------------------- тест 1
bool TestFence(Ctx& c)
{
    printf("\n== Тест 1: acquire fence из vkQueueSignalReleaseImageOHOS ==\n");
    Img img = Import(c, AllocNativeBuffer());
    printf("формат изображения %d\n", int(img.format));

    const int clears = 600;  // ~600 полных заливок 1920x1080: заметная работа для HD 620
    VkCommandBuffer cmd = BeginCmd(c, 0);
    Barrier(cmd, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageSubresourceRange range { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    for (int i = 0; i < clears; i++) {
        VkClearColorValue v = ToClear((i & 1) ? COLOR_BG : COLOR_CURSOR);
        vkCmdClearColorImage(cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
        Barrier(cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    VkClearColorValue fin = ToClear(COLOR_FINAL);
    vkCmdClearColorImage(cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &fin, 1, &range);
    CHECK(vkEndCommandBuffer(cmd));

    VkSemaphore rendered = MakeSemaphore(c);
    VkSubmitInfo si { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &rendered;
    const auto t0 = Clock::now();
    CHECK(vkQueueSubmit(c.q[0], 1, &si, VK_NULL_HANDLE));
    int fd = -1;
    CHECK(c.signalRelease(c.q[0], 1, &rendered, img.image, &fd));
    const double tIssued = MsSince(t0);
    const int immediately = (fd >= 0) ? PollFd(fd, 0) : 1;
    const int waited = (fd >= 0) ? PollFd(fd, 10000) : 1;
    const double tFence = MsSince(t0);
    CHECK(vkQueueWaitIdle(c.q[0]));
    const double tIdle = MsSince(t0);

    std::vector<uint32_t> px = Readback(c, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    size_t bad = 0;
    for (uint32_t v : px) {
        bad += (v != COLOR_FINAL);
    }

    printf("fd=%d, выдан через %.2f мс\n", fd, tIssued);
    printf("сразу после выдачи fence %s\n", immediately > 0 ? "УЖЕ СРАБОТАЛ" : "ещё не сработал (правильно)");
    printf("fence сработал через %.2f мс (poll=%d), очередь простаивает через %.2f мс\n", tFence, waited, tIdle);
    printf("содержимое после работы: %s (%zu неверных пикселей)\n", bad == 0 ? "верное" : "НЕВЕРНОЕ", bad);

    // fence сработал заметно раньше, чем закончилась работа GPU, — fence не защищает кадр
    const bool early = (fd < 0) || (immediately > 0 && tIdle > 5.0) || (tIdle - tFence > 5.0);
    printf("ИТОГ теста 1: %s\n", early ? "ОШИБКА: fence срабатывает раньше окончания рендера" : "OK");
    if (fd >= 0) {
        close(fd);
    }
    vkDestroySemaphore(c.dev, rendered, nullptr);
    vkFreeCommandBuffers(c.dev, c.pool[0], 1, &cmd);
    Release(c, img);
    OH_NativeBuffer_Unreference(img.nb);
    return !early;
}

// ---------------------------------------------------------------- тест 2
struct Rect {
    int32_t x, y, w, h;
};

Rect CursorAt(uint32_t frame)
{
    const double a = frame * 0.05;
    int32_t cx = int32_t(W / 2 + 300 * std::cos(a));
    int32_t cy = int32_t(H / 2 + 300 * std::sin(a));
    return { cx - CURSOR / 2, cy - CURSOR / 2, CURSOR, CURSOR };
}

Rect Union(const Rect& a, const Rect& b)
{
    int32_t x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y);
    int32_t x1 = std::max(a.x + a.w, b.x + b.w), y1 = std::max(a.y + a.h, b.y + b.h);
    return { x0, y0, x1 - x0, y1 - y0 };
}

struct Check {
    size_t badOutside = 0;
    size_t badInside = 0;
    int32_t minRow = INT32_MAX, maxRow = -1;
};

Check Verify(const std::vector<uint32_t>& px, const Rect& cursor)
{
    Check r;
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            const bool in = int32_t(x) >= cursor.x && int32_t(x) < cursor.x + cursor.w && int32_t(y) >= cursor.y &&
                int32_t(y) < cursor.y + cursor.h;
            const uint32_t v = px[size_t(y) * W + x];
            if (in ? (v != COLOR_CURSOR) : (v != COLOR_BG)) {
                (in ? r.badInside : r.badOutside)++;
                r.minRow = std::min<int32_t>(r.minRow, int32_t(y));
                r.maxRow = std::max<int32_t>(r.maxRow, int32_t(y));
            }
        }
    }
    return r;
}

struct Pending {
    Img tmp;  // импорт буфера на один кадр, как у CompThread
    int fd = -1;
};

bool TestPartial(Ctx& c, uint32_t frames, uint32_t paceUs, bool sameQueue)
{
    printf("\n== Тест 2: частичная перерисовка в %u буфера + копирование другой очередью, %u кадров ==\n",
        SCREEN_BUFS, frames);
    const int copyQ = sameQueue ? 0 : 1;

    Img screen[SCREEN_BUFS];
    Img fb[FB_BUFS];
    VkImageView views[SCREEN_BUFS];
    VkFramebuffer fbs[SCREEN_BUFS];
    for (auto& s : screen) {
        s = Import(c, AllocNativeBuffer());
    }
    for (auto& f : fb) {
        f = Import(c, AllocNativeBuffer());
    }
    const VkFormat fmt = screen[0].format;

    VkAttachmentDescription att {};
    att.format = fmt;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference ref { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub {};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpci { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpci.attachmentCount = 1;
    rpci.pAttachments = &att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    VkRenderPass rp;
    CHECK(vkCreateRenderPass(c.dev, &rpci, nullptr, &rp));

    // Начальная полная заливка фоном (как первая полная отрисовка при возрасте буфера 0).
    {
        VkCommandBuffer cmd = BeginCmd(c, 0);
        VkImageSubresourceRange range { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkClearColorValue bg = ToClear(COLOR_BG);
        for (auto& s : screen) {
            Barrier(cmd, s.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            vkCmdClearColorImage(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &bg, 1, &range);
            Barrier(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        }
        SubmitAndWait(c, 0, cmd);
    }
    for (uint32_t i = 0; i < SCREEN_BUFS; i++) {
        VkImageViewCreateInfo vci { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vci.image = screen[i].image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = fmt;
        vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        CHECK(vkCreateImageView(c.dev, &vci, nullptr, &views[i]));
        VkFramebufferCreateInfo fci { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fci.renderPass = rp;
        fci.attachmentCount = 1;
        fci.pAttachments = &views[i];
        fci.width = W;
        fci.height = H;
        fci.layers = 1;
        CHECK(vkCreateFramebuffer(c.dev, &fci, nullptr, &fbs[i]));
    }

    VkSemaphore rendered[SCREEN_BUFS];
    VkSemaphore copied[SCREEN_BUFS];
    int releaseFd[SCREEN_BUFS];
    for (uint32_t i = 0; i < SCREEN_BUFS; i++) {
        rendered[i] = MakeSemaphore(c);
        copied[i] = MakeSemaphore(c);
        releaseFd[i] = -1;
    }
    std::deque<Pending> pending;
    std::vector<VkCommandBuffer> cmdsToFree[2];
    Rect lastCursor[SCREEN_BUFS] {};
    uint32_t lastFb = 0;
    uint32_t lastFbFromScreen = 0;
    double waitReleaseMs = 0;

    const auto t0 = Clock::now();
    for (uint32_t k = 0; k < frames; k++) {
        const uint32_t i = k % SCREEN_BUFS;
        // Буфер снова в работе: дождаться, пока предыдущее копирование из него завершится
        // (release fence ScreenNode у RS).
        if (releaseFd[i] >= 0) {
            const auto tw = Clock::now();
            PollFd(releaseFd[i], 2000);
            waitReleaseMs += MsSince(tw);
            close(releaseFd[i]);
            releaseFd[i] = -1;
        }
        // Освободить импорты прошлых кадров, чьё копирование уже завершилось.
        while (!pending.empty() && (pending.front().fd < 0 || PollFd(pending.front().fd, 0) > 0)) {
            if (pending.front().fd >= 0) {
                close(pending.front().fd);
            }
            Release(c, pending.front().tmp);
            pending.pop_front();
        }

        // «UniRender»: частичная перерисовка в буфер i
        const Rect cur = CursorAt(k);
        Rect damage = cur;
        for (uint32_t back = 1; back <= SCREEN_BUFS && back <= k; back++) {
            damage = Union(damage, CursorAt(k - back));
        }
        VkCommandBuffer rcmd = BeginCmd(c, 0);
        VkClearValue unused {};
        VkRenderPassBeginInfo rbi { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rbi.renderPass = rp;
        rbi.framebuffer = fbs[i];
        rbi.renderArea = { { damage.x, damage.y }, { uint32_t(damage.w), uint32_t(damage.h) } };
        rbi.clearValueCount = 1;
        rbi.pClearValues = &unused;
        vkCmdBeginRenderPass(rcmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        VkClearAttachment ca {};
        ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ca.colorAttachment = 0;
        ca.clearValue.color = ToClear(COLOR_BG);
        VkClearRect cr { rbi.renderArea, 0, 1 };
        vkCmdClearAttachments(rcmd, 1, &ca, 1, &cr);
        ca.clearValue.color = ToClear(COLOR_CURSOR);
        cr.rect = { { cur.x, cur.y }, { uint32_t(cur.w), uint32_t(cur.h) } };
        vkCmdClearAttachments(rcmd, 1, &ca, 1, &cr);
        vkCmdEndRenderPass(rcmd);
        CHECK(vkEndCommandBuffer(rcmd));
        VkSubmitInfo rsi { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        rsi.commandBufferCount = 1;
        rsi.pCommandBuffers = &rcmd;
        rsi.signalSemaphoreCount = 1;
        rsi.pSignalSemaphores = &rendered[i];
        CHECK(vkQueueSubmit(c.q[0], 1, &rsi, VK_NULL_HANDLE));
        cmdsToFree[0].push_back(rcmd);
        lastCursor[i] = cur;

        // «CompThread»: новый импорт того же буфера (UNDEFINED), полное копирование в FrameBuffer
        Pending p;
        p.tmp = Import(c, screen[i].nb);
        const uint32_t f = k % FB_BUFS;
        VkCommandBuffer ccmd = BeginCmd(c, copyQ);
        Barrier(ccmd, p.tmp.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        Barrier(ccmd, fb[f].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy region {};
        region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.extent = { W, H, 1 };
        vkCmdCopyImage(ccmd, p.tmp.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fb[f].image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        CHECK(vkEndCommandBuffer(ccmd));
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo csi { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        csi.waitSemaphoreCount = 1;
        csi.pWaitSemaphores = &rendered[i];
        csi.pWaitDstStageMask = &waitStage;
        csi.commandBufferCount = 1;
        csi.pCommandBuffers = &ccmd;
        csi.signalSemaphoreCount = 1;
        csi.pSignalSemaphores = &copied[i];
        CHECK(vkQueueSubmit(c.q[copyQ], 1, &csi, VK_NULL_HANDLE));
        cmdsToFree[copyQ].push_back(ccmd);
        int fd = -1;
        CHECK(c.signalRelease(c.q[copyQ], 1, &copied[i], fb[f].image, &fd));
        releaseFd[i] = (fd >= 0) ? dup(fd) : -1;
        p.fd = fd;
        pending.push_back(p);
        lastFb = f;
        lastFbFromScreen = i;

        // Командные буферы освобождать пачками, когда очередь заведомо их выполнила.
        if (cmdsToFree[0].size() + cmdsToFree[1].size() > 64) {
            CHECK(vkDeviceWaitIdle(c.dev));
            for (int qi = 0; qi < 2; qi++) {
                if (!cmdsToFree[qi].empty()) {
                    vkFreeCommandBuffers(c.dev, c.pool[qi], uint32_t(cmdsToFree[qi].size()), cmdsToFree[qi].data());
                    cmdsToFree[qi].clear();
                }
            }
        }
        if (paceUs > 0) {
            usleep(paceUs);
        }
    }
    CHECK(vkDeviceWaitIdle(c.dev));
    const double total = MsSince(t0);
    printf("кадров %u за %.0f мс (%.1f к/с), ожидание release fence %.0f мс\n", frames, total,
        frames * 1000.0 / total, waitReleaseMs);

    bool ok = true;
    for (uint32_t i = 0; i < SCREEN_BUFS; i++) {
        std::vector<uint32_t> px = Readback(c, screen[i].image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        Check r = Verify(px, lastCursor[i]);
        printf("ScreenNode[%u]: вне курсора неверных %zu, в курсоре неверных %zu", i, r.badOutside, r.badInside);
        if (r.maxRow >= 0) {
            printf(", строки %d..%d", r.minRow, r.maxRow);
        }
        printf("\n");
        ok = ok && r.badOutside == 0 && r.badInside == 0;
    }
    {
        std::vector<uint32_t> px = Readback(c, fb[lastFb].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        Check r = Verify(px, lastCursor[lastFbFromScreen]);
        printf("FrameBuffer[%u] (копия ScreenNode[%u]): вне курсора неверных %zu, в курсоре неверных %zu", lastFb,
            lastFbFromScreen, r.badOutside, r.badInside);
        if (r.maxRow >= 0) {
            printf(", строки %d..%d", r.minRow, r.maxRow);
        }
        printf("\n");
        ok = ok && r.badOutside == 0 && r.badInside == 0;
    }
    printf("ИТОГ теста 2: %s\n", ok ? "OK" : "ОШИБКА: содержимое буфера испорчено вне области отрисовки");

    for (auto& p : pending) {
        if (p.fd >= 0) {
            close(p.fd);
        }
        Release(c, p.tmp);
    }
    for (int qi = 0; qi < 2; qi++) {
        if (!cmdsToFree[qi].empty()) {
            vkFreeCommandBuffers(c.dev, c.pool[qi], uint32_t(cmdsToFree[qi].size()), cmdsToFree[qi].data());
        }
    }
    for (uint32_t i = 0; i < SCREEN_BUFS; i++) {
        if (releaseFd[i] >= 0) {
            close(releaseFd[i]);
        }
        vkDestroySemaphore(c.dev, rendered[i], nullptr);
        vkDestroySemaphore(c.dev, copied[i], nullptr);
        vkDestroyFramebuffer(c.dev, fbs[i], nullptr);
        vkDestroyImageView(c.dev, views[i], nullptr);
        Release(c, screen[i]);
        OH_NativeBuffer_Unreference(screen[i].nb);
    }
    for (auto& f : fb) {
        Release(c, f);
        OH_NativeBuffer_Unreference(f.nb);
    }
    vkDestroyRenderPass(c.dev, rp, nullptr);
    return ok;
}

}  // namespace

int main(int argc, char** argv)
{
    const uint32_t frames = (argc > 1) ? uint32_t(atoi(argv[1])) : 2000;
    const uint32_t paceUs = (argc > 2) ? uint32_t(atoi(argv[2])) : 0;
    const bool sameQueue = (argc > 3) && strcmp(argv[3], "same") == 0;

    Ctx c;
    InitVulkan(c);
    const bool fenceOk = TestFence(c);
    const bool partialOk = TestPartial(c, frames, paceUs, sameQueue);

    for (auto& pool : c.pool) {
        vkDestroyCommandPool(c.dev, pool, nullptr);
    }
    vkDestroyDevice(c.dev, nullptr);
    vkDestroyInstance(c.inst, nullptr);
    printf("\nВСЕГО: тест 1 %s, тест 2 %s\n", fenceOk ? "OK" : "ОШИБКА", partialOk ? "OK" : "ОШИБКА");
    return (fenceOk && partialOk) ? 0 : 1;
}
