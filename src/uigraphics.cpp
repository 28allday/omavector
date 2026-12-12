#include "uigraphics.h"
#include "gpuselection.h"
#include "quickbackend.h"
#include <QGuiApplication>
#include <QQuickWindow>
#include <QSettings>
#include <memory>

namespace {
QString savedPreference() {
    return QSettings().value("graphics/interface", "auto").toString() == "software" ? "software" : "auto";
}
}
UiGraphics::UiGraphics(QObject *parent) : QObject(parent), m_preference(savedPreference()),
    m_status(qApp->property("omaInterfaceSelection").toString()) {
    if (m_status.isEmpty()) m_status = tr("Interface not initialised");
}
void UiGraphics::selectBackend(QGuiApplication &app) {
    // Explicit environment settings take priority over the application setting.
    if (qEnvironmentVariableIsEmpty("OMA_GPU_UI") && qEnvironmentVariableIsEmpty("QT_QUICK_BACKEND")
        && qEnvironmentVariableIsEmpty("QSG_RHI_BACKEND") && savedPreference() == "software")
        qputenv("OMA_GPU_UI", "software");
    QString device;
    if (qgetenv("OMA_GPU_UI") != "software" && qgetenv("QT_QUICK_BACKEND").isEmpty()
        && (qgetenv("QSG_RHI_BACKEND").isEmpty() || qgetenv("QSG_RHI_BACKEND") == "vulkan")
        && ((app.platformName() != "offscreen" && app.platformName() != "minimal") || qgetenv("OMA_GPU_UI") == "vulkan"))
        device = GpuSelection::select(app);
    QString status = QuickBackend::select(app);
    if (!device.isEmpty()) status += "\n" + device;
    app.setProperty("omaInterfaceSelection", status);
}
void UiGraphics::setPreference(const QString &value) {
    if ((value != "auto" && value != "software") || m_preference == value) return;
    m_preference = value; QSettings().setValue("graphics/interface", value); emit changed();
}
void UiGraphics::observe(QQuickWindow *window) {
    QuickBackend::guardWindow(window);
    const auto report = [this, window] {
        // Read the renderer interface on the render thread, then publish only
        // the value to QML on the GUI thread. Never retain device resources.
        const auto api = window->rendererInterface()->graphicsApi();
        const auto device = GpuSelection::activeDevice(window);
        QMetaObject::invokeMethod(this, [this, api, device] {
            QString name;
            switch (api) {
            case QSGRendererInterface::Vulkan: name = tr("Vulkan"); break;
            case QSGRendererInterface::Software: name = tr("Software (CPU)"); break;
            case QSGRendererInterface::OpenGL: name = tr("OpenGL"); break;
            case QSGRendererInterface::Direct3D11: name = tr("Direct3D 11"); break;
            case QSGRendererInterface::Direct3D12: name = tr("Direct3D 12"); break;
            case QSGRendererInterface::Metal: name = tr("Metal"); break;
            default: name = tr("Other Qt backend"); break;
            }
            const auto reason = qApp->property("omaInterfaceSelection").toString();
            m_status = tr("Active interface: %1").arg(name);
            if (!device.isEmpty()) m_status += tr("\nActive GPU: %1").arg(device);
            if (!reason.isEmpty()) m_status += "\n" + reason;
            emit changed();
        }, Qt::QueuedConnection);
    };
    connect(window, &QQuickWindow::sceneGraphInitialized, this, report, Qt::DirectConnection);
    // The software/basic loop can initialize synchronously while QML is
    // constructing a visible window, before objectCreated reaches the caller.
    // Native device resources are only read from a rendering callback.
    if (window->isSceneGraphInitialized()) {
        auto connection = std::make_shared<QMetaObject::Connection>();
        *connection = connect(window, &QQuickWindow::beforeRendering, this, [connection, report] {
            QObject::disconnect(*connection); report();
        }, Qt::DirectConnection);
        window->update();
    }
}
