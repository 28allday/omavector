// Choosing how the Qt Quick interface draws: Vulkan when an isolated probe
// proves the device works, Qt's software path otherwise, and a graceful
// restart into software if the renderer fails later. Document rendering is
// separate from this (see canvassurface / skiagpusurface).
#pragma once
#include <QString>
class QGuiApplication;
class QQuickWindow;

namespace QuickBackend {
// Call before loading application data or starting any service. Returns -1
// during a normal launch, otherwise the exit status of the isolated probe
// run (`--interface-probe`).
int probeMain(QGuiApplication &);
// Call before constructing any Quick window. Respects explicit Qt backend
// overrides (QT_QUICK_BACKEND, QSG_RHI_BACKEND) and OMA_GPU_UI=software|vulkan;
// automatic mode probes Vulkan, then falls back to Qt's software path. Also
// watches every Quick window that appears, popups included, and attaches
// renderer-error recovery before its first frame.
QString select(QGuiApplication &);
// Renderer creation failures end the process with this status; main() then
// unwinds its services and locks and calls restartSoftware().
constexpr int SoftwareRestart = 73;
void guardWindow(QQuickWindow *);
int restartSoftware(int argc, char **argv);
}
