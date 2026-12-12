#include "gpuselection.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QScreen>
#include <cstdio>
#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
#define OV_VULKAN 1
#include <QVulkanInstance>
#include <QVulkanFunctions>
#else
#define OV_VULKAN 0
#endif

namespace {
QByteArray read(const QString &path) { QFile file(path); return file.open(QIODevice::ReadOnly) ? file.readAll().trimmed() : QByteArray(); }
QString pci(const QString &path) { return QFileInfo(QFileInfo(path).canonicalFilePath()).fileName(); }
QString typeName(int type) {
    // VkPhysicalDeviceType's stable numeric values, also used in probe JSON.
    return type == 2 ? QStringLiteral("discrete") : type == 1 ? QStringLiteral("integrated")
        : type == 4 ? QStringLiteral("CPU") : QStringLiteral("other");
}
}
int GpuSelection::chooseDevice(const QJsonArray &devices, const QString &displayPci, const QString &bootPci) {
    int chosen = -1, score = -1;
    for (const auto &value : devices) {
        const auto device = value.toObject(); const int type = device["type"].toInt();
        if (!device["graphics"].toBool() || type == 4) continue;
        const QString address = device["pci"].toString();
        const int rank = !displayPci.isEmpty() && address == displayPci ? 100
            : !bootPci.isEmpty() && address == bootPci ? 90 : type == 2 ? 30 : type == 1 ? 20 : 10;
        if (rank > score) { score = rank; chosen = device["index"].toInt(-1); }
    }
    return chosen;
}
int GpuSelection::probeMain(QGuiApplication &app) {
    if (!app.arguments().contains(QStringLiteral("--omavector-gpu-info"))) return -1;
    QJsonObject result; QJsonArray devices;
    const QString screen = app.primaryScreen() ? app.primaryScreen()->name() : QString();
    QString displayPci, bootPci;
#ifdef Q_OS_LINUX
    const QDir drm(QStringLiteral("/sys/class/drm"));
    QStringList matches;
    for (const QString &name : drm.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (QRegularExpression(QStringLiteral("^card[0-9]+$")).match(name).hasMatch()) {
            if (read(drm.filePath(name+"/device/boot_vga")) == "1") bootPci = pci(drm.filePath(name+"/device"));
        } else if (!screen.isEmpty() && name.endsWith("-"+screen) && read(drm.filePath(name+"/status")) == "connected") {
            const QString card = name.section('-', 0, 0); matches.append(pci(drm.filePath(card+"/device")));
        }
    }
    matches.removeDuplicates(); if (matches.size() == 1) displayPci = matches.first();
#endif
#if OV_VULKAN
    QVulkanInstance instance; instance.setApiVersion(QVersionNumber(1, 1));
    if (!instance.create()) return 1;
    auto *f = instance.functions(); uint32_t count = 0;
    if (f->vkEnumeratePhysicalDevices(instance.vkInstance(), &count, nullptr) != VK_SUCCESS || !count) return 1;
    QList<VkPhysicalDevice> physical(count);
    if (f->vkEnumeratePhysicalDevices(instance.vkInstance(), &count, physical.data()) != VK_SUCCESS) return 1;
    for (uint32_t i = 0; i < count; ++i) {
        const auto device = physical[i]; VkPhysicalDeviceProperties properties{}; f->vkGetPhysicalDeviceProperties(device, &properties);
        uint32_t queueCount = 0; f->vkGetPhysicalDeviceQueueFamilyProperties(device, &queueCount, nullptr);
        QList<VkQueueFamilyProperties> queues(queueCount); f->vkGetPhysicalDeviceQueueFamilyProperties(device, &queueCount, queues.data());
        bool graphics = false; for (const auto &queue : queues) graphics |= queue.queueCount && (queue.queueFlags & VK_QUEUE_GRAPHICS_BIT);
        VkFormatProperties format{}; f->vkGetPhysicalDeviceFormatProperties(device, VK_FORMAT_R32G32B32A32_SFLOAT, &format);
        VkPhysicalDeviceMemoryProperties memory{}; f->vkGetPhysicalDeviceMemoryProperties(device, &memory);
        quint64 localBytes = 0; for (uint32_t heap = 0; heap < memory.memoryHeapCount; ++heap)
            if (memory.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) localBytes += memory.memoryHeaps[heap].size;
        QString address;
        uint32_t extensionCount = 0; f->vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);
        QList<VkExtensionProperties> extensions(extensionCount);
        if (f->vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, extensions.data()) == VK_SUCCESS) {
            bool hasPci = false; for (const auto &extension : extensions) hasPci |= QByteArray(extension.extensionName) == VK_EXT_PCI_BUS_INFO_EXTENSION_NAME;
            if (hasPci) {
                VkPhysicalDevicePCIBusInfoPropertiesEXT bus{}; bus.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
                VkPhysicalDeviceProperties2 details{}; details.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2; details.pNext = &bus;
                f->vkGetPhysicalDeviceProperties2(device, &details);
                address = QStringLiteral("%1:%2:%3.%4").arg(bus.pciDomain, 4, 16, QLatin1Char('0')).arg(bus.pciBus, 2, 16, QLatin1Char('0')).arg(bus.pciDevice, 2, 16, QLatin1Char('0')).arg(bus.pciFunction);
            }
        }
        devices.append(QJsonObject{{"index", int(i)}, {"name", QString::fromUtf8(properties.deviceName)}, {"type", int(properties.deviceType)},
            {"kind", typeName(properties.deviceType)}, {"pci", address}, {"graphics", graphics},
            {"floatTexture", bool(format.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)},
            {"maxTextureSize", int(properties.limits.maxImageDimension2D)}, {"localMemoryMiB", double(localBytes / (1024*1024))}});
    }
#endif
    result = {{"devices", devices}, {"primaryDisplay", screen}, {"displayPci", displayPci}, {"bootPci", bootPci},
              {"selectedIndex", chooseDevice(devices, displayPci, bootPci)}};
    std::puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
    return devices.isEmpty() ? 1 : 0;
}
QString GpuSelection::select(QGuiApplication &app) {
    // Keep loader/device overrides intentional. In particular, an ICD filter
    // may expose only the iGPU even while the dGPU drives the desktop.
    QProcess process; process.start(app.applicationFilePath(), {QStringLiteral("--omavector-gpu-info")});
    if (!process.waitForStarted(1000) || !process.waitForFinished(4000)) {
        process.kill(); process.waitForFinished(1000); return QStringLiteral("GPU discovery unavailable; using Qt device selection");
    }
    const auto info = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() || info.isEmpty())
        return QStringLiteral("GPU discovery unavailable; using Qt device selection");
    app.setProperty("omaGpuInventory", info.toVariantMap());
    int index = info["selectedIndex"].toInt(-1);
    if (qEnvironmentVariableIsSet("QT_VK_PHYSICAL_DEVICE_INDEX"))
        return QStringLiteral("Explicit Qt GPU index %1").arg(QString::fromLocal8Bit(qgetenv("QT_VK_PHYSICAL_DEVICE_INDEX")));
    for (const char *key : {"DRI_PRIME", "MESA_VK_DEVICE_SELECT", "__NV_PRIME_RENDER_OFFLOAD"})
        if (qEnvironmentVariableIsSet(key)) return QStringLiteral("GPU selection follows %1").arg(QString::fromLatin1(key));
    if (index < 0) {
        // A software Vulkan implementation should not be mistaken for the
        // system GPU. Keep the complete, predictable Qt software fallback.
        qputenv("OMA_GPU_UI", "software");
        return QStringLiteral("No hardware Vulkan graphics device; CPU rendering");
    }
    qputenv("QT_VK_PHYSICAL_DEVICE_INDEX", QByteArray::number(index));
    for (const auto &value : info["devices"].toArray()) {
        const auto device = value.toObject(); if (device["index"].toInt(-1) != index) continue;
        const auto address = device["pci"].toString();
        const QString reason = !address.isEmpty() && address == info["displayPci"].toString() ? QStringLiteral("main display")
            : !address.isEmpty() && address == info["bootPci"].toString() ? QStringLiteral("system boot display") : QStringLiteral("available graphics hardware");
        return QStringLiteral("Selected %1 (%2; %3)").arg(device["name"].toString(), device["kind"].toString(), reason);
    }
    return {};
}
QString GpuSelection::activeDevice(QQuickWindow *window) {
#if OV_VULKAN
    if (window->rendererInterface()->graphicsApi() == QSGRendererInterface::Vulkan) {
        auto *instance = window->vulkanInstance();
        auto *device = static_cast<VkPhysicalDevice *>(window->rendererInterface()->getResource(window, QSGRendererInterface::PhysicalDeviceResource));
        if (instance && device) {
            VkPhysicalDeviceProperties properties{}; instance->functions()->vkGetPhysicalDeviceProperties(*device, &properties);
            return QStringLiteral("%1 (%2)").arg(QString::fromUtf8(properties.deviceName), typeName(properties.deviceType));
        }
    }
#else
    Q_UNUSED(window);
#endif
    return {};
}
