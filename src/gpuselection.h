#pragma once
#include <QJsonArray>
#include <QString>
class QGuiApplication;
class QQuickWindow;

namespace GpuSelection {
// Pure policy: prefer the display's PCI device, then the boot display GPU,
// then discrete/integrated hardware. Never infer suitability from vendor ID.
int chooseDevice(const QJsonArray &devices, const QString &displayPci, const QString &bootPci);
int probeMain(QGuiApplication &app);
QString select(QGuiApplication &app);
// Called on Qt's render thread; copies values, never retains native handles.
QString activeDevice(QQuickWindow *window);
}
