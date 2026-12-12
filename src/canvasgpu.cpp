#include "canvasgpu.h"
#ifdef HAVE_SKIA_VULKAN
#include "core/skiapainter.h"
#include "core/skiagpusurface.h"
#include <rhi/qrhi.h>
#include <rhi/qrhi_platform.h>
#include <QVulkanInstance>
#include <QDebug>
#include <QImage>
#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/gpu/ganesh/GrDirectContext.h"
#include "include/gpu/ganesh/GrBackendSurface.h"
#include "include/gpu/ganesh/SkSurfaceGanesh.h"
#include "include/gpu/ganesh/vk/GrVkDirectContext.h"
#include "include/gpu/ganesh/vk/GrVkBackendSurface.h"
#include "include/gpu/ganesh/vk/GrVkTypes.h"
#include "include/gpu/vk/VulkanBackendContext.h"
#include "include/gpu/vk/VulkanMutableTextureState.h"
#include "src/gpu/vk/vulkanmemoryallocator/VulkanMemoryAllocatorPriv.h"
#include "src/gpu/GpuTypesPriv.h"
#include <stdexcept>
#include <unordered_map>
#include <cstring>

namespace CanvasGpu {
namespace {
// Ganesh 3bd3310 includes HOST_WRITE in GENERAL image access masks, but its
// ALL_COMMANDS stage does not include HOST (VUID 02819). Correct that pairing
// at this client's dispatch boundary without a change to Skia itself.
// All Ganesh calls, including destruction, are scoped to their device's real
// dispatch function. This also supports multiple devices on one Qt thread.
thread_local PFN_vkCmdPipelineBarrier activeBarrier = nullptr;
class DispatchScope {
public:
    explicit DispatchScope(PFN_vkCmdPipelineBarrier proc) : previous(activeBarrier) { activeBarrier = proc; }
    ~DispatchScope() { activeBarrier = previous; }
private:
    PFN_vkCmdPipelineBarrier previous;
};
VKAPI_ATTR void VKAPI_CALL pipelineBarrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkPipelineStageFlags dst,
    VkDependencyFlags flags, uint32_t memoryCount, const VkMemoryBarrier *memory,
    uint32_t bufferCount, const VkBufferMemoryBarrier *buffers, uint32_t imageCount, const VkImageMemoryBarrier *images) {
    const auto includeHost = [&](VkAccessFlags read, VkAccessFlags write) {
        constexpr VkAccessFlags host = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT;
        if (read & host) src |= VK_PIPELINE_STAGE_HOST_BIT;
        if (write & host) dst |= VK_PIPELINE_STAGE_HOST_BIT;
    };
    for (uint32_t i=0; i<memoryCount; ++i) includeHost(memory[i].srcAccessMask, memory[i].dstAccessMask);
    for (uint32_t i=0; i<bufferCount; ++i) includeHost(buffers[i].srcAccessMask, buffers[i].dstAccessMask);
    for (uint32_t i=0; i<imageCount; ++i) includeHost(images[i].srcAccessMask, images[i].dstAccessMask);
    Q_ASSERT(activeBarrier);
    activeBarrier(cmd, src, dst, flags, memoryCount, memory, bufferCount, buffers, imageCount, images);
}
}
class Context {
public:
    sk_sp<GrDirectContext> skia;
    PFN_vkCmdPipelineBarrier barrier = nullptr;
    uint32_t queueFamily = 0;
    quint64 frameBudget = 256*1024*1024;
    ~Context() {
        DispatchScope dispatch(barrier);
        // Layer and mesh buffers reference this context; let them go while it
        // and its device are still usable.
        SkiaPainter::clearGpuCaches();
        // Only shutdown waits. Ordinary frames submit to the shared queue
        // without readback or a CPU/GPU fence wait.
        if (skia && !skia->abandoned()) skia->flushAndSubmit(GrSyncCpu::kYes);
        skia.reset();
    }
};
std::shared_ptr<Context> createContext(QRhi *rhi) {
    if (!rhi || rhi->backend() != QRhi::Vulkan) return {};
    static thread_local std::unordered_map<QRhi *, std::weak_ptr<Context>> contexts;
    if (auto existing = contexts[rhi].lock(); existing && !existing->skia->abandoned()) return existing;
    for (auto it=contexts.begin(); it!=contexts.end();) {
        if (it->second.expired()) it=contexts.erase(it); else ++it;
    }
    const auto *native = static_cast<const QRhiVulkanNativeHandles *>(rhi->nativeHandles());
    if (!native || !native->inst || !native->dev || !native->gfxQueue) return {};
    auto *instance = native->inst;
    const auto version = instance->apiVersion();
    if (version < QVersionNumber(1, 1)) return {};
    skgpu::VulkanBackendContext backend;
    backend.fInstance = instance->vkInstance(); backend.fPhysicalDevice = native->physDev;
    backend.fDevice = native->dev; backend.fQueue = native->gfxQueue;
    backend.fGraphicsQueueIndex = native->gfxQueueFamilyIdx;
    backend.fMaxAPIVersion = VK_MAKE_VERSION(version.majorVersion(), version.minorVersion(), std::max(0, version.microVersion()));
    const auto deviceProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(instance->getInstanceProcAddr("vkGetDeviceProcAddr"));
    const auto instanceProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(instance->getInstanceProcAddr("vkGetInstanceProcAddr"));
    if (!deviceProc || !instanceProc) return {};
    const auto barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(deviceProc(native->dev, "vkCmdPipelineBarrier"));
    if (!barrier) return {};
    DispatchScope dispatch(barrier);
    backend.fGetProc = [instanceProc, deviceProc](const char *name, VkInstance inst, VkDevice device) -> PFN_vkVoidFunction {
        if (std::strcmp(name, "vkCmdPipelineBarrier") == 0) return reinterpret_cast<PFN_vkVoidFunction>(pipelineBarrier);
        return device ? deviceProc(device, name) : instanceProc(inst, name);
    };
    const auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(backend.fGetProc("vkEnumerateInstanceVersion", VK_NULL_HANDLE, VK_NULL_HANDLE));
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(backend.fGetProc("vkGetPhysicalDeviceProperties", backend.fInstance, VK_NULL_HANDLE));
    uint32_t loaderVersion = 0;
    if (!enumerate || !properties || enumerate(&loaderVersion) != VK_SUCCESS || loaderVersion < VK_API_VERSION_1_1) return {};
    VkPhysicalDeviceProperties physical{}; properties(native->physDev, &physical);
    if (physical.apiVersion < VK_API_VERSION_1_1) return {};
    // No optional feature is assumed enabled on Qt's device. Core 1.1 is enough.
    backend.fMemoryAllocator = skgpu::VulkanMemoryAllocators::Make(backend, skgpu::ThreadSafe::kNo);
    if (!backend.fMemoryAllocator) return {};
    auto context = std::make_shared<Context>();
    context->barrier = barrier;
    GrContextOptions options;
    // Permit GPU path atlases/tessellation: zero forces complex coverage
    // paths through repeated CPU preparation on every zoom. Eight samples
    // retain finer edge coverage than the four-sample default. Skia caps this
    // to device support; resource caches remain subject to the budget below.
    options.fDisableDistanceFieldPaths = true;
    options.fInternalMultisampleCount = 8;
    // Skia otherwise disables its GPU path atlas on newer Intel hardware.
    // Opt into its guarded support; format/sample queries and the existing
    // older-generation workarounds still decide what this device can use.
    options.fAllowMSAAOnNewIntel = true;
    context->skia = GrDirectContexts::MakeVulkan(backend, options);
    if (!context->skia) return {};
    context->queueFamily = native->gfxQueueFamilyIdx;
    // A bounded cache on either integrated or dedicated graphics. Driver
    // allocations for the QML interface are independent of this budget.
    const auto memoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(backend.fGetProc("vkGetPhysicalDeviceMemoryProperties", backend.fInstance, VK_NULL_HANDLE));
    VkPhysicalDeviceMemoryProperties memory{};
    if (memoryProperties) memoryProperties(native->physDev, &memory);
    quint64 localBytes = 0;
    for (uint32_t i=0; i<memory.memoryHeapCount; ++i)
        if (memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) localBytes = std::max<quint64>(localBytes, memory.memoryHeaps[i].size);
    if (localBytes) context->frameBudget = std::clamp<quint64>(localBytes/16, 32*1024*1024, 512*1024*1024);
    // Also bounds memory use on a large GPU.
    bool validBudget = false;
    const auto requestedBudget = qEnvironmentVariableIntValue("OMAVECTOR_GPU_BUDGET_MIB", &validBudget);
    if (validBudget && requestedBudget > 0) context->frameBudget = std::min(context->frameBudget, quint64(std::clamp(requestedBudget, 16, 512))*1024*1024);
    // The image cache already uses half of this allowance. Ganesh also owns
    // vertex/index upload buffers, pipelines and scratch surfaces. Its combined
    // resource cache needs more than that same half, or image layers evict
    // reusable upload buffers and large selections reallocate them every
    // frame. Keep both within the device-derived
    // allowance; retained images still use half and frame allocations keep
    // their own independent limit.
    context->skia->setResourceCacheLimit(context->frameBudget /
        (qEnvironmentVariableIsSet("OMAVECTOR_NO_GPU_UPLOAD_HEADROOM") ? 2 : 1));
    qInfo("Canvas Vulkan context: Skia, shared Qt device/queue");
    contexts[rhi] = context;
    return context;
}
struct Texture::Impl {
    std::shared_ptr<Context> context;
    std::unique_ptr<QRhiTexture> texture;
    sk_sp<SkSurface> surface;
    qreal dpr = 1;
    Format format = Format::Linear;
    QImage pending;
    bool uploadFailed = false;
};
Texture::Texture(QRhi *rhi, std::shared_ptr<Context> context, QSize size, qreal dpr, Format format) : d(std::make_unique<Impl>()) {
    d->context = std::move(context); d->dpr = dpr; d->format = format;
    const bool linear = format != Format::Display, fullFloat = format == Format::Linear32;
    const auto rhiFormat = fullFloat ? QRhiTexture::RGBA32F : linear ? QRhiTexture::RGBA16F : QRhiTexture::RGBA8;
    const int bytesPerPixel = fullFloat ? 16 : linear ? 8 : 4;
    if (fullFloat) {
        const qint64 bytes = qint64(size.width()) * size.height() * 16;
        const int inFlight = rhi->resourceLimit(QRhi::FramesInFlight);
        // Ganesh rounds dynamic staging buffers to power-of-two/midpoint bins
        // (at most 1.5 times the request), with a 64 KiB staging minimum. Allow
        // one extra buffer until Ganesh observes the older submission's fence,
        // plus the target image. Unsupported/low-budget devices use QRhi.
        const quint64 staging = quint64(std::max<qint64>(64 * 1024, bytes + bytes / 2));
        if (!d->context || bytes <= 0 || inFlight < 1 || inFlight > 8
            || quint64(bytes) + staging * quint64(inFlight + 1) > d->context->frameBudget)
            throw std::runtime_error("CPU float upload exceeds reusable-buffer allowance");
    }
    if (!d->context || qint64(size.width())*size.height()*bytesPerPixel > 128*1024*1024
        || !rhi->isTextureFormatSupported(rhiFormat, QRhiTexture::RenderTarget))
        throw std::runtime_error(linear ? "Vulkan floating-point render targets unavailable" : "Vulkan 8-bit render targets unavailable");
    DispatchScope dispatch(d->context->barrier);
    d->texture.reset(rhi->newTexture(rhiFormat, size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
    if (!d->texture->create()) throw std::runtime_error("Cannot allocate the Vulkan canvas");
    const auto native = d->texture->nativeTexture();
    GrVkImageInfo info;
    info.fImage = reinterpret_cast<VkImage>(native.object);
    info.fImageLayout = VkImageLayout(native.layout);
    info.fFormat = fullFloat ? VK_FORMAT_R32G32B32A32_SFLOAT : linear ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    info.fImageUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.fLevelCount = 1; info.fCurrentQueueFamily = d->context->queueFamily;
    const auto backend = GrBackendTextures::MakeVk(size.width(), size.height(), info);
    // No colour space: overlay pixels are the interface's own sRGB numbers,
    // exactly as the uploaded overlay image carried them.
    d->surface = SkSurfaces::WrapBackendTexture(d->context->skia.get(), backend, kTopLeft_GrSurfaceOrigin, 0,
                                                fullFloat ? kRGBA_F32_SkColorType : linear ? kRGBA_F16_SkColorType : kRGBA_8888_SkColorType, nullptr, nullptr);
    if (!d->surface) throw std::runtime_error("Cannot wrap the Qt canvas texture for Vulkan painting");
    setFiltering(Nearest);
}
Texture::~Texture() {
    auto context = d->context;
    DispatchScope dispatch(context->barrier);
    d.reset();
}
QRhiTexture *Texture::rhiTexture() const { return d->texture.get(); }
QSize Texture::textureSize() const { return d->texture->pixelSize(); }
void Texture::setCpuImage(const QImage &image) {
    if (d->format != Format::Linear32 || image.format() != QImage::Format_RGBA32FPx4_Premultiplied
        || image.size() != textureSize()) throw std::runtime_error("CPU float upload layout mismatch");
    d->pending = image;
}
void Texture::commitTextureOperations(QRhi *, QRhiResourceUpdateBatch *batch) {
    QImage image = std::move(d->pending);
    if (image.isNull()) return;
    if (!d->uploadFailed) {
        try { upload(image); return; }
        catch (const std::exception &e) {
            d->uploadFailed = true; qWarning() << "CPU upload cache fallback:" << e.what();
        }
    }
    // Upload errors must not escape Qt's render loop. The same full-precision
    // texture can receive the complete frame through QRhi's ordinary path.
    const QRhiTextureSubresourceUploadDescription data(image);
    batch->uploadTexture(d->texture.get(), QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, data)}));
}
void Texture::upload(const QImage &image) {
    DispatchScope dispatch(d->context->barrier);
    if (d->context->skia->abandoned() || d->format != Format::Linear32
        || image.format() != QImage::Format_RGBA32FPx4_Premultiplied || image.size() != textureSize())
        throw std::runtime_error("CPU float upload is unavailable");
    const auto info = SkImageInfo::Make(image.width(), image.height(), kRGBA_F32_SkColorType, kPremul_SkAlphaType);
    const bool written = d->surface->getCanvas()->writePixels(info, image.constBits(), size_t(image.bytesPerLine()), 0, 0);
    const auto state = skgpu::MutableTextureStates::MakeVulkan(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, d->context->queueFamily);
    d->context->skia->flush(d->surface.get(), GrFlushInfo(), &state);
    if (!d->context->skia->submit()) {
        d->context->skia->abandonContext();
        throw std::runtime_error("CPU float upload submission failed");
    }
    d->texture->setNativeLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!written || qEnvironmentVariableIsSet("OMAVECTOR_TEST_CPU_STAGING_FAILURE"))
        throw std::runtime_error("CPU float upload failed");
    if (qEnvironmentVariableIsSet("OMAVECTOR_TRACE_CPU_STAGING")) {
        size_t bytes = 0; d->context->skia->getResourceCacheUsage(nullptr, &bytes);
        qWarning() << "CPU-STAGING-UPLOAD" << bytes << d->context->frameBudget;
    }
}
Texture::PaintStats Texture::paint(const std::function<void(Painter &)> &paintScene) {
    DispatchScope dispatch(d->context->barrier);
    if (d->context->skia->abandoned()) throw std::runtime_error("Vulkan canvas context lost");
    d->surface->getCanvas()->clear(SK_ColorTRANSPARENT);
    SkiaPainter::setGpuCacheBudget(d->context->frameBudget/2);
    SkiaGpuSurface::beginFrame(d->context->frameBudget);
    std::exception_ptr failure;
    try {
        SkiaPainter painter(d->surface.get(), d->dpr); paintScene(painter);
        if (qEnvironmentVariableIsSet("OMAVECTOR_TEST_CANVAS_GPU_FAILURE")) throw std::runtime_error("Injected Vulkan canvas failure");
    } catch (...) { failure = std::current_exception(); }
    // updatePaintNode runs on the render thread, before Qt submits this frame.
    // Submit our independent command buffers first on the SAME graphics queue;
    // the final barrier makes all writes visible to Qt's fragment sampling.
    const auto state = skgpu::MutableTextureStates::MakeVulkan(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, d->context->queueFamily);
    d->context->skia->flush(d->surface.get(), GrFlushInfo(), &state);
    if (!d->context->skia->submit()) {
        d->context->skia->abandonContext();
        throw std::runtime_error("Vulkan canvas submission failed");
    }
    d->texture->setNativeLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    // Drain partial work before the failed texture is released; fallback
    // paints the complete frame using the CPU image in this same update.
    if (failure) std::rethrow_exception(failure);
    const auto stats = SkiaGpuSurface::frameStats();
    return {stats.passes, stats.effects, stats.allocateNs / 1e6, stats.bytes, d->context->frameBudget, SkiaPainter::gpuCacheBytes(), SkiaPainter::gpuCacheBudget(), SkiaPainter::gpuVectorTileHits(), SkiaPainter::gpuVectorTileBuilds()};
}
}
#endif
