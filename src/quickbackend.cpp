#include "quickbackend.h"
#include <QGuiApplication>
#include <QProcess>
#include <QQuickWindow>
#include <QQuickRenderControl>
#include <QQuickGraphicsConfiguration>
#include <QDebug>
#include <QEvent>
#include <atomic>
#include <memory>
#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
#define OMAVECTOR_QUICK_VULKAN 1
#include <QVulkanInstance>
#else
#define OMAVECTOR_QUICK_VULKAN 0
#endif
#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

namespace QuickBackend {
namespace {
class WindowRecoveryFilter final : public QObject {
public:
    using QObject::QObject;
    bool eventFilter(QObject *object, QEvent *event) override {
        if (event->type() == QEvent::Show)
            if (auto *window = qobject_cast<QQuickWindow *>(object)) guardWindow(window);
        return QObject::eventFilter(object, event);
    }
};
const char kProbeFlag[] = "--interface-probe";
}

int probeMain(QGuiApplication &app) {
    if (!app.arguments().contains(QLatin1String(kProbeFlag))) return -1;
#if OMAVECTOR_QUICK_VULKAN
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    QVulkanInstance instance;
    instance.setExtensions(QQuickGraphicsConfiguration::preferredInstanceExtensions());
    instance.setApiVersion(QVersionNumber(1, 1));
    if (!instance.create()) return 1;
    QQuickRenderControl control;
    QQuickWindow window(&control);
    window.setVulkanInstance(&instance);
    bool error = false;
    QObject::connect(&window, &QQuickWindow::sceneGraphError, &window,
        [&](QQuickWindow::SceneGraphError, const QString &) { error = true; }, Qt::DirectConnection);
    const bool ready = control.initialize();
    control.invalidate();
    return ready && !error ? 0 : 1;
#else
    return 1;
#endif
}

QString select(QGuiApplication &app) {
    if (!app.property("_omavectorWindowRecovery").toBool()) {
        app.installEventFilter(new WindowRecoveryFilter(&app));
        app.setProperty("_omavectorWindowRecovery", true);
    }
    const auto preference = qgetenv("OMA_GPU_UI").toLower();
    const auto qtBackend = qgetenv("QT_QUICK_BACKEND").toLower();
    const auto rhi = qgetenv("QSG_RHI_BACKEND").toLower();
    QString reason;
    if (preference == "software" || qtBackend == "software") reason = QStringLiteral("Software interface requested");
    else if (!qtBackend.isEmpty() || (!rhi.isEmpty() && rhi != "vulkan"))
        return QStringLiteral("Using the explicitly selected Qt interface backend");
    else if (preference != "vulkan" && (app.platformName() == "offscreen" || app.platformName() == "minimal"))
        reason = QStringLiteral("Software interface for the headless platform");
    else {
        // The probe runs in a separate process so a driver that crashes on
        // device creation cannot take the application down with it.
        QProcess probe;
        probe.setProcessChannelMode(QProcess::MergedChannels);
        probe.start(app.applicationFilePath(), {QLatin1String(kProbeFlag)});
        const bool finished = probe.waitForStarted(1000) && probe.waitForFinished(4000);
        if (finished && probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0) {
            // MangoHud 0.8.4's overlay has shared ImGui state that can race
            // when separate Qt window render threads present concurrently.
            // Keep Vulkan and the overlay, but serialize Quick rendering in
            // this process. Never override an explicit Qt render-loop choice.
            const bool serialOverlay = qgetenv("MANGOHUD") == "1"
                && qgetenv("DISABLE_MANGOHUD") != "1" && qEnvironmentVariableIsEmpty("QSG_RENDER_LOOP");
            if (serialOverlay) qputenv("QSG_RENDER_LOOP", "basic");
            QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
            return QStringLiteral("Vulkan interface; Qt device initialisation passed")
                + (serialOverlay ? QStringLiteral("; serial Qt rendering for MangoHud compatibility") : QString());
        }
        if (!finished) { probe.kill(); probe.waitForFinished(1000); }
        reason = QStringLiteral("Vulkan interface unavailable; using software rendering");
    }
    QQuickWindow::setSceneGraphBackend(QStringLiteral("software"));
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    return reason;
}

void guardWindow(QQuickWindow *window) {
    if (!window || window->property("_omavectorRecoveryGuarded").toBool()) return;
    window->setProperty("_omavectorRecoveryGuarded", true);
    auto requested = std::make_shared<std::atomic_bool>(false);
    QObject::connect(window, &QQuickWindow::sceneGraphError, window,
        [requested](QQuickWindow::SceneGraphError, const QString &reason) {
            if (requested->exchange(true)) return;
            qWarning().noquote() << "Qt interface renderer failed:" << reason;
            const bool software = QQuickWindow::sceneGraphBackend() == QStringLiteral("software") || qgetenv("OMA_GPU_UI") == "software";
            QMetaObject::invokeMethod(qApp, [software] { QCoreApplication::exit(software ? 1 : SoftwareRestart); }, Qt::QueuedConnection);
        }, Qt::DirectConnection);
}

int restartSoftware(int argc, char **argv) {
    Q_UNUSED(argc);
    qputenv("OMA_GPU_UI", "software");
    qputenv("QT_QUICK_BACKEND", "software");
    qunsetenv("QSG_RHI_BACKEND");
#ifdef Q_OS_UNIX
    execvp(argv[0], argv);
    qWarning("Could not restart the interface with software rendering");
    return 1;
#else
    QStringList args;
    for (int i = 1; i < argc; ++i) args << QString::fromLocal8Bit(argv[i]);
    return QProcess::startDetached(QString::fromLocal8Bit(argv[0]), args) ? 0 : 1;
#endif
}
}
