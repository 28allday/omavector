#include "exporttask.h"
#include "importtask.h"
#include <QSurfaceFormat>
#include <QColorSpace>
// OmaVector — vector illustration, typography and export for Linux.
// Qt Quick UI over a C++ document engine; one binary.
#include <QGuiApplication>
#include <QIcon>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlError>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <QUrl>
#include <QDebug>

#include "backend.h"
#include "windowmanager.h"
#include "portalfiledialog.h"
#include "uigraphics.h"
#include "quickbackend.h"
#include "canvasitem.h"
#include "historymodel.h"
#include "objectmodel.h"

#include "scripting.h"
#include "agentcli.h"
#include <QFile>
#include <QFileInfo>
#include <QTextStream>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QElapsedTimer>
#include <QDateTime>
#include <QJsonArray>
#include <QPainter>
#include "gpuselection.h"
#include <cstdio>

namespace {
// Command-line scripting: `omavector [file.svg] --script run.js [-- args…]`
// or `-e "code"`; no window, the Qt platform goes offscreen unless set.
struct CliScript { bool wanted = false; bool help = false; QString file, code; QStringList docs, args; bool listCommands = false; };
CliScript parseCli(int argc, char *argv[]) {
    CliScript c;
    for (int i = 1; i < argc; ++i) {
        const QString a = QString::fromLocal8Bit(argv[i]);
        if (a == QLatin1String("--")) { for (++i; i < argc; ++i) c.args << QString::fromLocal8Bit(argv[i]); break; }
        else if ((a == QLatin1String("--script") || a == QLatin1String("-s")) && i + 1 < argc) { c.wanted = true; c.file = QString::fromLocal8Bit(argv[++i]); }
        else if ((a == QLatin1String("--eval") || a == QLatin1String("-e")) && i + 1 < argc) { c.wanted = true; c.code = QString::fromLocal8Bit(argv[++i]); }
        else if (a == QLatin1String("--commands")) { c.wanted = true; c.listCommands = true; }
        else if (a == QLatin1String("--help") || a == QLatin1String("-h")) { c.help = true; }
        else if (!a.startsWith(QLatin1Char('-'))) c.docs << a;
    }
    return c;
}

// Diagnostic timing. Measures requested canvas updates through frameSwapped,
// including CPU preparation and swap submission, without a busy animation loop.
void afterOpening(int delay, QObject *context, Backend *backend, std::function<void()> callback) {
    auto *gate=new QObject(context);
    auto ready=[gate,context,backend,delay,callback]{
        if(backend->opening())return;
        gate->disconnect();gate->deleteLater();
        if(backend->lastImportResult().contains("success")&&!backend->lastImportResult().value("success").toBool()){qWarning().noquote()<<QJsonDocument::fromVariant(backend->lastImportResult()).toJson(QJsonDocument::Compact);QCoreApplication::exit(2);return;}
        QTimer::singleShot(delay,context,callback);
    };
    QObject::connect(backend,&Backend::openingChanged,gate,ready);ready();
}
// Captures wait for the background reference preview to finish. This applies
// to diagnostic captures only; normal interaction never waits on a renderer worker.
void afterPreview(QQuickWindow *window, std::function<void()> callback) {
    auto *timer = new QTimer(window);
    auto elapsed = std::make_shared<QElapsedTimer>(); elapsed->start();
    QObject::connect(timer, &QTimer::timeout, window, [window,timer,elapsed,callback] {
        auto *canvas = window->findChild<VectorCanvas *>(QStringLiteral("canvas"));
        if (canvas && canvas->renderingStats().value("pdfPreviewPending").toBool()) {
            if (elapsed->elapsed() < 12000) return;
            qWarning("Background artwork preview did not finish before capture");
            QCoreApplication::exit(1); return;
        }
        timer->stop(); timer->deleteLater(); callback();
    });
    QTimer::singleShot(600, timer, [timer] { timer->start(50); });
}
void startCanvasBenchmark(QQuickWindow *window, Backend *backend) {
    const auto output = qgetenv("OMAVECTOR_CANVAS_BENCHMARK_OUTPUT");
    if (output.isEmpty()) return;
    auto *canvas = window->findChild<VectorCanvas *>(QStringLiteral("canvas"));
    if (!canvas) { QCoreApplication::exit(1); return; }
    const QString operation = QString::fromLocal8Bit(qgetenv("OMAVECTOR_CANVAS_BENCHMARK_MODE"));
    // Sample count: more frames give a steadier tail.
    const int frames = std::clamp(qEnvironmentVariableIntValue("OMAVECTOR_CANVAS_BENCHMARK_FRAMES"), 0, 600) ?: 30;
    using Clock = std::chrono::steady_clock;
    const auto milliseconds = [](Clock::duration elapsed) { return std::chrono::duration<double, std::milli>(elapsed).count(); };
    struct State {
        int frame = -3;
        bool pending = false, finished = false;
        Clock::time_point started;
        std::atomic<quint64> requested{0};
        quint64 synchronized = 0; // Render thread only; written during synchronization.
        QJsonArray samples, startupSamples;
        double selectionMs = 0, pressMs = 0;
        quint64 overlays = 0;
        qint64 measurementStart = 0;
        QPointF moveStart;
    };
    auto state = std::make_shared<State>(); auto *owner = new QObject(window);
    // Carry the request through synchronization to its own swap notification.
    // Reading current canvas counters in a queued callback can instead match an
    // older swap to a newer request that synchronized before callback delivery.
    QObject::connect(window, &QQuickWindow::beforeSynchronizing, owner, [=] {
        state->synchronized = state->requested.load();
    }, Qt::DirectConnection);
    const auto step = [=] {
        state->overlays = canvas->renderingStats().value("overlayRenders").toULongLong();
        state->pending = true; state->started = Clock::now();
        ++state->requested;
        if (state->frame == 5) state->measurementStart = QDateTime::currentMSecsSinceEpoch();
        if (operation == "pan") canvas->panBy(4, 2);
        else if (operation == "zoom") canvas->zoomAt(canvas->zoom()*1.015, QPointF(canvas->width()/2, canvas->height()/2));
        else if (operation == "draw") canvas->move(180 + state->frame*3, 150 + state->frame*2);
        else if (operation == "tools") canvas->move(canvas->width() - 24 - state->frame*2, canvas->height() - 24 - state->frame);
        else if (operation == "move") canvas->move(state->moveStart.x() + state->frame*2, state->moveStart.y() + state->frame);
        else if (operation == "anchordrag") canvas->move(state->moveStart.x() + (state->frame + 4)*2, state->moveStart.y() + (state->frame + 4));
        else canvas->update();
    };
    const auto presented = [=](quint64 request, Clock::time_point swapped) {
        const auto notified = Clock::now();
        if (!state->pending || request != state->requested.load()) return;
        const auto stats = canvas->renderingStats();
        if (stats.value("overlayRenders").toULongLong() == state->overlays) return;
        state->pending = false;
        // Everything else Qt Quick rasterizes for this frame: the rulers and
        // any visible swatch or outline pane, each into its own texture.
        double panels = 0;
        for (const auto *item : window->findChildren<const PanelPaintedItem *>()) if (item->isVisible()) panels += item->lastPaintMs();
        const QJsonObject sample{{"frameMs", milliseconds(swapped - state->started)},
            {"requestId", qint64(request)}, {"notificationDelayMs", milliseconds(notified - swapped)},
            {"measurementOverheadMs", milliseconds(Clock::now() - notified)},
            {"prepareMs", stats.value("lastPrepareMs").toDouble()},
            {"syncPrepareMs", stats.value("lastSyncPrepareMs").toDouble()}, {"detachedMs", stats.value("lastDetachedPaintMs").toDouble()},
            {"overlayMs", stats.value("lastOverlayMs").toDouble()}, {"panelMs", panels},
            {"layerAllocMs", stats.value("gpuLayerAllocMs").toDouble()},
            {"brushMs", stats.value("lastBrushMs").toDouble()}, {"brushExpansions", double(stats.value("lastBrushExpansions").toULongLong())},
            {"pointerMs", stats.value("lastPointerMs").toDouble()}, {"syncMs", stats.value("lastSyncDelayMs").toDouble()}};
        if (state->frame >= 0) state->samples.append(sample);
        else state->startupSamples.append(sample);
        if (++state->frame < frames) { QTimer::singleShot(0, owner, step); return; }
        const auto finish = [=] {
            const auto stats = canvas->renderingStats();
            // The frame a run ends on, and the CPU's drawing of the same state,
            // so the two can be compared.
            const qreal dpr = window->devicePixelRatio();
            if (const auto grab = qgetenv("OMAVECTOR_CANVAS_BENCHMARK_GRAB"); !grab.isEmpty()) {
                const QString path = QString::fromLocal8Bit(grab);
                window->grabWindow().save(path);
                QImage reference(QSize(qCeil(canvas->width()*dpr), qCeil(canvas->height()*dpr)), QImage::Format_ARGB32_Premultiplied);
                reference.setDevicePixelRatio(dpr);
                { QPainter painter(&reference); canvas->paintReference(&painter); }
                reference.save(path + QStringLiteral(".reference.png"));
            }
            const auto rect = canvas->mapRectToScene(canvas->boundingRect());
            const bool wasEditing = backend->editing();
            double commitMs = 0;
            if (qEnvironmentVariableIsSet("OMAVECTOR_CANVAS_BENCHMARK_COMMIT") && backend->editing()) {
                QElapsedTimer timer; timer.start(); backend->endEdit(QStringLiteral("Benchmark move"));
                commitMs = timer.nsecsElapsed()/1e6;
            }
            const auto report = QJsonDocument(QJsonObject{{"mode", operation}, {"samples", state->samples}, {"commitMs", commitMs},
                {"frameTiming", "request-to-matching-frameSwapped"},
                {"startupSamples", state->startupSamples}, {"selectionMs", state->selectionMs}, {"pressMs", state->pressMs}, {"measurementStartEpochMs", state->measurementStart},
                {"import", QJsonObject::fromVariantMap(backend->lastImportResult())},
                {"selectedIds", QJsonArray::fromStringList(backend->selectedIds())}, {"editing", wasEditing},
                {"canvas", QJsonObject::fromVariantMap(stats)}, {"width", canvas->width()}, {"height", canvas->height()}, {"dpr", dpr},
                {"canvasRect", QJsonArray{rect.x()*dpr, rect.y()*dpr, rect.width()*dpr, rect.height()*dpr}}}).toJson();
            QSaveFile file(QString::fromLocal8Bit(output));
            const bool saved = file.open(QIODevice::WriteOnly) && file.write(report) == report.size() && file.commit();
            state->finished = true;
            // Keep the callback receiver until window teardown has stopped the
            // render thread; a direct swap callback may still be queuing work.
            canvas->cancelInteraction(); QCoreApplication::exit(saved ? 0 : 1);
        };
        if (qEnvironmentVariableIsSet("OMAVECTOR_CANVAS_BENCHMARK_SETTLED")) QTimer::singleShot(500, owner, finish);
        else finish();
    };
    QObject::connect(window, &QQuickWindow::frameSwapped, owner, [=] {
        const auto swapped = Clock::now();
        const auto request = state->synchronized;
        // Capture on the render thread; GUI notification and report collection
        // are measured separately and must not inflate the frame latency.
        QMetaObject::invokeMethod(owner, [=] { presented(request, swapped); }, Qt::QueuedConnection);
    }, Qt::DirectConnection);
    afterOpening(500, owner, backend, [=] {
        // "backend.key=value" plus "select=all", to turn on the
        // chrome and selection whose overlays are measured.
        const QString props = QString::fromLocal8Bit(qgetenv("OMAVECTOR_CANVAS_BENCHMARK_PROPS"));
        for (const QString &pair : props.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
            const int eq = pair.indexOf(QLatin1Char('='));
            if (eq <= 0) continue;
            QString key = pair.left(eq).trimmed();
            const QString value = pair.mid(eq + 1).trimmed();
            if (key == QLatin1String("close")) {
                if (auto *dialog = window->findChild<QObject *>(value)) QMetaObject::invokeMethod(dialog, "close");
                continue;
            }
            if (key == QLatin1String("select") && value == QLatin1String("all")) { QElapsedTimer timer; timer.start(); backend->selectAll(); state->selectionMs += timer.nsecsElapsed()/1e6; continue; }
            if (key == QLatin1String("fit") && value == QLatin1String("all")) { canvas->fitAll(); continue; }
            if (!key.startsWith(QLatin1String("backend."))) continue;
            key = key.mid(8);
            backend->setProperty(key.toUtf8().constData(), value == QLatin1String("true") ? QVariant(true) : value == QLatin1String("false") ? QVariant(false) : QVariant(value));
        }
        if (operation == "draw") { backend->setTool("rect"); canvas->press(110, 100); }
        // Every tool overlay at once: the node handles of a whole selection,
        // under a live marquee, with the grid, guides and snapping visible.
        if (operation == "tools") { backend->setTool("node"); backend->selectAll(); canvas->press(canvas->width() - 8, canvas->height() - 8); }
        // The everyday drag: pick up whatever is under the pointer and move it.
        if (operation == "move") {
            backend->setTool("select");
            state->moveStart = QPointF(canvas->width()/2, canvas->height()/2);
            auto hit = [&](const QPointF &p) { return !backend->hitTest(canvas->viewToDoc(p), 4/canvas->zoom()).isEmpty(); };
            // A drawing can have empty space at the viewport centre: find
            // artwork to pick up, so the drag is not a marquee.
            if (!hit(state->moveStart)) {
                bool found=false;
                for (int ring=1; ring<=5 && !found; ++ring) for (const QPointF &direction : {QPointF(-1,0),QPointF(1,0),QPointF(0,-1),QPointF(0,1),QPointF(-1,-1),QPointF(1,1),QPointF(-1,1),QPointF(1,-1)}) {
                    const QPointF p(canvas->width()*(.5+direction.x()*ring*.04),canvas->height()*(.5+direction.y()*ring*.04));
                    if (hit(p)) { state->moveStart=p; found=true; break; }
                }
            }
            QElapsedTimer timer; timer.start();
            canvas->press(state->moveStart.x(),state->moveStart.y());
            state->pressMs = timer.nsecsElapsed()/1e6;
        }
        if (operation == "anchordrag") {
            backend->setTool("node");
            QElapsedTimer timer; timer.start();
            backend->selectAll();
            canvas->selectAllAnchors();
            state->selectionMs += timer.nsecsElapsed()/1e6;
            const auto nodes = backend->selectedNodes();
            QPointF anchorPos(canvas->width()/2, canvas->height()/2);
            for (const Node *n : nodes) {
                if (n->type == NodeType::Path && !n->path.subs.isEmpty() && !n->path.subs.first().anchors.isEmpty()) {
                    anchorPos = (n->worldTransform() * canvas->viewTransform()).map(n->path.subs.first().anchors.first().p);
                    break;
                }
            }
            state->moveStart = anchorPos;
            timer.restart();
            canvas->press(anchorPos.x(), anchorPos.y());
            state->pressMs = timer.nsecsElapsed()/1e6;
        }
        step();
    });
    afterOpening(30000, owner, backend, [state] {
        // Session shutdown can run a nested event loop after the completed
        // report is saved. Its time is not an unfinished interaction sample.
        if (!state->finished) { qWarning("Canvas benchmark did not finish"); QCoreApplication::exit(1); }
    });
}
}

static int runApplication(int argc, char *argv[]) {
    const bool importWorker = argc == 2 && QByteArray(argv[1]) == "--import-worker";
    if (importWorker) { prepareImportWorker(); qputenv("QT_QPA_PLATFORM", "offscreen"); qputenv("QT_QPA_PLATFORMTHEME", ""); }
    const bool exportWorker = argc == 2 && QByteArray(argv[1]) == "--export-worker";
    if (exportWorker) { prepareExportWorker(); qputenv("QT_QPA_PLATFORM", "offscreen"); qputenv("QT_QPA_PLATFORMTHEME", ""); }
    QStringList commandArguments; for (int i=0;i<argc;++i) commandArguments << QString::fromLocal8Bit(argv[i]);
    const bool agentCli = AgentCli::requested(commandArguments);
    const CliScript cli = parseCli(argc, argv);
    if (cli.help && agentCli) {
        const auto usage = AgentCli::help(commandArguments).toUtf8();
        std::fwrite(usage.constData(), 1, size_t(usage.size()), stdout);
        return 0;
    }
    if (cli.help) {
        std::puts("omavector [document.svg]                    open the interface\n"
                  "omavector --version                         print the version\n"
                  "omavector [document.svg] --script run.js [-- args…]\n"
                  "                                            run a script headless: `backend` is the document, print() writes to stdout\n"
                  "omavector [document.svg] -e \"code\"          run one line of script\n"
                  "omavector --commands                        list every command and property a script can use\n"
                  "Exit status 0 when the script ran, 1 on a script error, 2 when a document could not be opened.");
        const auto structuredHelp = AgentCli::help().toUtf8();
        std::fwrite(structuredHelp.constData(), 1, size_t(structuredHelp.size()), stdout);
        return 0;
    }
    if (agentCli) { qputenv("QT_QPA_PLATFORM", "offscreen"); qputenv("QT_QPA_PLATFORMTHEME", ""); }
    if (cli.wanted && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    QSurfaceFormat surface = QSurfaceFormat::defaultFormat(); surface.setColorSpace(QColorSpace(QColorSpace::SRgb)); QSurfaceFormat::setDefaultFormat(surface);
    QGuiApplication app(argc, argv);
    app.setOrganizationName(QStringLiteral("omavector"));
    app.setApplicationName(QStringLiteral("omavector"));
    app.setApplicationVersion(QStringLiteral(OMAVECTOR_VERSION));
    if (importWorker) return runImportWorker();
    if (exportWorker) return runExportWorker();
    // Probes must never create a document backend, session, recovery or IPC lock.
    if (const int probe = GpuSelection::probeMain(app); probe >= 0) return probe;
    if (const int probe = QuickBackend::probeMain(app); probe >= 0) return probe;
    app.setDesktopFileName(QStringLiteral("omavector"));
    app.setWindowIcon(QIcon::fromTheme(QStringLiteral("omavector")));
    QQuickStyle::setStyle(QStringLiteral("Basic"));

    qmlRegisterType<VectorCanvas>("OmaVector.Canvas", 1, 0, "VectorCanvas");
    qmlRegisterType<CanvasRuler>("OmaVector.Canvas", 1, 0, "CanvasRuler");
    qmlRegisterType<GradientPreview>("OmaVector.Canvas", 1, 0, "GradientPreview");
    qmlRegisterType<PatternPreview>("OmaVector.Canvas", 1, 0, "PatternPreview");
    qmlRegisterType<SymbolPreview>("OmaVector.Canvas", 1, 0, "SymbolPreview");
    qmlRegisterType<TextOutlinePreview>("OmaVector.Canvas", 1, 0, "TextOutlinePreview");
    qmlRegisterType<PortalFileDialog>("OmaVector.System", 1, 0, "PortalFileDialog");

    if (agentCli) return AgentCli::run(commandArguments);

    if (cli.wanted) {
        Backend backend;
        QTextStream out(stdout), err(stderr);
        if (cli.listCommands) { for (const QString &c : Scripting::commands(&backend)) out << c << '\n'; return 0; }
        for (const QString &doc : cli.docs) if (!backend.openPath(doc)) { err << "cannot open " << doc << '\n'; return 2; }
        const ScriptResult r = !cli.file.isEmpty() ? Scripting::runFile(&backend, cli.file, cli.args) : Scripting::run(&backend, cli.code, QStringLiteral("-e"), cli.args);
        for (const QString &line : r.output) out << line << '\n';
        out.flush();
        if (!r.ok) { err << (cli.file.isEmpty() ? QStringLiteral("-e") : cli.file) << ':' << r.line << ": " << r.error << '\n'; return 1; }
        if (!r.value.isEmpty() && cli.file.isEmpty()) out << r.value << '\n';
        return 0;
    }

    // A diagnostic capture (OMAVECTOR_GRAB) is a private window: it never hands
    // its file to a running desktop, owns the saved session or takes launches.
    // A capture that seeds a private profile's session opts in with
    // OMAVECTOR_GRAB_SESSION=1 to capture that session's restore.
    const bool capture = !qEnvironmentVariableIsEmpty("OMAVECTOR_GRAB");
    const bool captureSession = capture && qgetenv("OMAVECTOR_GRAB_SESSION") == "1";
    const int forwarded = capture ? 0 : WindowManager::forwardLaunch(cli.docs);
    if (forwarded == 1) return 0;
    if (forwarded == 2) { qWarning() << "The running desktop did not confirm the request. It may be busy; try again."; return 1; }
    const bool rendererRestart = qgetenv("_OMAVECTOR_RENDERER_RESTART") == "1";
    qunsetenv("_OMAVECTOR_RENDERER_RESTART");
    UiGraphics::selectBackend(app);
    WindowManager desktop;
    Backend *primary = desktop.createWindow();
    if (!primary) return -1;
    const auto sessionReady = [&](bool restored) {
        if (!restored && !capture) {
            // Another desktop may have acquired the lock while we started.
            const int retry = WindowManager::forwardLaunch(cli.docs);
            if (retry == 1) { QTimer::singleShot(0, &app, [] { QCoreApplication::quit(); }); return; }
            if (retry == 2) { qWarning() << "The running desktop did not confirm the request. Try again when it is ready."; QTimer::singleShot(0, &app, [] { QCoreApplication::exit(1); }); return; }
        }
        desktop.listenForLaunches();
        // A restarted window reopens its tabs from the session; without one,
        // it opens what it was asked to (unsaved work is in recovery copies).
        if (!rendererRestart || !restored) desktop.openPaths(cli.docs);
    };
    if (capture && !captureSession) desktop.openPaths(cli.docs);
    // Holding the session lock, accept launches at once: they queue until the
    // restore finishes, so a second start never runs beside it without a lock.
    else if (desktop.startSessionAsync({}, sessionReady)) desktop.listenForLaunches();
    else sessionReady(false);
    Backend &backend = *primary;
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &desktop, [&desktop] { desktop.saveSession(); });

    if (auto *window = desktop.windowFor(primary)) startCanvasBenchmark(window, primary);

    // Diagnostic capture: OMAVECTOR_GRAB=/path.png renders the window once
    // it has settled, saves the picture and quits.
    if (const QByteArray grab = qgetenv("OMAVECTOR_GRAB"); !grab.isEmpty()) {
        if (auto *window = desktop.windowFor(primary)) {
            const int delay = qEnvironmentVariableIntValue("OMAVECTOR_GRAB_DELAY") > 0 ? qEnvironmentVariableIntValue("OMAVECTOR_GRAB_DELAY") : 2500;
            afterOpening(delay, window, &backend, [window, grab, &backend, &desktop, rendererRestart] {
                // "name=value" lands on the window; "backend.name=value" on the backend.
                const QString props = rendererRestart ? QString() : QString::fromLocal8Bit(qgetenv("OMAVECTOR_GRAB_PROPS"));
                for (const QString &pair : props.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
                    const int eq = pair.indexOf(QLatin1Char('='));
                    if (eq <= 0) continue;
                    QString key = pair.left(eq).trimmed();
                    const QString value = pair.mid(eq + 1).trimmed();
                    QObject *target = window;
                    if (key.startsWith(QLatin1String("backend."))) { key = key.mid(8); target = &backend; }
                    // "backend.select=id,id" selects objects, so a panel can be captured with a selection.
                    if (target == &backend && key == QLatin1String("select")) { backend.selectIds(value.split(QLatin1Char(','), Qt::SkipEmptyParts)); continue; }
                    // "canvas.drag=x1,y1,x2,y2" (document units) presses and moves without releasing, so
                    // whatever the drag shows — smart guides, readouts — is in the grab.
                    if (key == QLatin1String("canvas.drag")) {
                        if (auto *canvas = window->findChild<VectorCanvas *>(QStringLiteral("canvas"))) {
                            const QStringList v = value.split(QLatin1Char(','));
                            if (v.size() == 4) {
                                const QPointF a = canvas->docToView(QPointF(v[0].toDouble(), v[1].toDouble())), z = canvas->docToView(QPointF(v[2].toDouble(), v[3].toDouble()));
                                canvas->press(a.x(), a.y()); canvas->move((a.x() + z.x()) / 2, (a.y() + z.y()) / 2); canvas->move(z.x(), z.y());
                            }
                        }
                        continue;
                    }
                    // "canvas.rotation=degrees" turns the view before the grab.
                    if (key == QLatin1String("canvas.rotation")) { if (auto *canvas = window->findChild<VectorCanvas *>(QStringLiteral("canvas"))) canvas->setRotation(value.toDouble()); continue; }
                    // "canvas.zoom=factor" zooms about the view centre (8 = 800%).
                    if (key == QLatin1String("canvas.zoom")) { if (auto *canvas = window->findChild<VectorCanvas *>(QStringLiteral("canvas"))) canvas->zoomTo(value.toDouble()); continue; }
                    // "canvas.performanceReport=true" audits the next frame; the grab report carries the result.
                    if (key == QLatin1String("canvas.performanceReport")) { if (auto *canvas = window->findChild<VectorCanvas *>(QStringLiteral("canvas"))) canvas->capturePerformanceReport(); continue; }
                    if (target == &backend && key == QLatin1String("editPattern")) { backend.editPattern(value); continue; }
                    // "open=objectName" opens a dialog (any child with an open() method), so a dialog can be captured.
                    if (key == QLatin1String("close")) {
                        if (auto *dialog = window->findChild<QObject *>(value)) QMetaObject::invokeMethod(dialog, "close");
                        continue;
                    }
                    if (key == QLatin1String("open")) {
                        if (QObject *dlg = window->findChild<QObject *>(value)) { if (!QMetaObject::invokeMethod(dlg, "open")) qWarning() << "grab: cannot open" << value; }
                        else qWarning() << "grab: no child named" << value;
                        continue;
                    }
                    // "backend.call=method:arg" invokes any invokable that takes one string.
                    if (target == &backend && key == QLatin1String("call")) {
                        const int colon = value.indexOf(QLatin1Char(':'));
                        const QString method = colon > 0 ? value.left(colon) : value, arg = colon > 0 ? value.mid(colon + 1) : QString();
                        if (!QMetaObject::invokeMethod(&backend, method.toUtf8().constData(), Q_ARG(QString, arg))) qWarning() << "grab: no such method" << method;
                        continue;
                    }
                    if (target == &backend && key == QLatin1String("editClip")) {
                        // "*" = the first clipped object in the document.
                        QString id = value;
                        if (id == QLatin1String("*")) { std::vector<Node *> all; backend.document()->root()->collect(all); for (Node *n : all) if (!n->clipRef.isEmpty()) { id = n->id; break; } }
                        backend.editClipPath(id, false);
                        continue;
                    }
                    const QVariant v = value == QLatin1String("true") ? QVariant(true) : value == QLatin1String("false") ? QVariant(false) : QVariant(value);
                    target->setProperty(key.toUtf8().constData(), v);
                }
                // Diagnostic: take the same queued scene-graph failure path
                // as Qt, once before the software restart.
                if (!rendererRestart && qEnvironmentVariableIsSet("OMAVECTOR_TEST_GRAPHICS_FAILURE")
                    && QQuickWindow::sceneGraphBackend() != QStringLiteral("software")) {
                    emit window->sceneGraphError(QQuickWindow::ContextNotAvailable, QStringLiteral("Injected renderer failure"));
                    return;
                }
                afterPreview(window, [window, grab, &desktop, &backend, rendererRestart] {
                    const QImage img = window->grabWindow();
                    bool saved = img.save(QString::fromLocal8Bit(grab));
                    if (!saved) qWarning() << "grab failed";
                    if (qEnvironmentVariableIsSet("OMAVECTOR_GRAB_ALL_WINDOWS")) {
                        const QFileInfo path(QString::fromLocal8Bit(grab)); int index = 0;
                        for (auto *b : desktop.backends()) if (auto *w = desktop.windowFor(b))
                            if (!w->grabWindow().save(path.absolutePath() + '/' + path.completeBaseName() + QStringLiteral("-window-%1.png").arg(++index))) { saved = false; qWarning() << "window grab failed"; }
                    }
                    if (const auto path = qgetenv("OMAVECTOR_GRAB_REPORT"); !path.isEmpty()) {
                        const auto *graphics = qobject_cast<UiGraphics *>(qmlEngine(window)->rootContext()->contextProperty("graphics").value<QObject *>());
                        auto *canvas = window->findChild<VectorCanvas *>(QStringLiteral("canvas"));
                        QJsonObject details{{"interface", graphics ? graphics->status() : QString()},
                            {"restarted", rendererRestart}, {"windows", desktop.backends().size()}};
                        details["import"] = QJsonObject::fromVariantMap(backend.lastImportResult());
                        if (canvas) {
                            details["canvas"] = QJsonObject::fromVariantMap(canvas->renderingStats());
                            details["performance"] = QJsonObject::fromVariantMap(canvas->performanceReport());
                            // What Qt Quick rasterized for the panels of this
                            // frame, for the capture report.
                            QJsonArray panels;
                            for (const auto *item : window->findChildren<const PanelPaintedItem *>())
                                if (item->isVisible() && item->paintCount() > 0)
                                    panels.append(QJsonObject{{"item", QString::fromLatin1(item->metaObject()->className())},
                                                              {"width", item->width()}, {"height", item->height()},
                                                              {"paints", item->paintCount()}, {"lastPaintMs", item->lastPaintMs()}});
                            details["panels"] = panels;
                            const auto rect = canvas->mapRectToScene(canvas->boundingRect()); const qreal dpr = window->devicePixelRatio();
                            details["canvasRect"] = QJsonArray{rect.x()*dpr, rect.y()*dpr, rect.width()*dpr, rect.height()*dpr};
                            if (const auto reference = qgetenv("OMAVECTOR_GRAB_CANVAS_REFERENCE"); !reference.isEmpty()) {
                                QImage pixels(QSize(qCeil(canvas->width()*dpr), qCeil(canvas->height()*dpr)), QImage::Format_ARGB32_Premultiplied); pixels.setDevicePixelRatio(dpr);
                                { QPainter painter(&pixels); canvas->paintReference(&painter); }
                                saved = pixels.save(QString::fromLocal8Bit(reference)) && saved;
                            }
                        }
                        const auto report = QJsonDocument(details).toJson();
                        QSaveFile file(QString::fromLocal8Bit(path));
                        saved = file.open(QIODevice::WriteOnly) && file.write(report) == report.size() && file.commit() && saved;
                    }
                    if (saved && qEnvironmentVariableIsSet("OMAVECTOR_GRAB_OVERLAY_PAIR")) {
                        auto *canvas = window->findChild<VectorCanvas *>(QStringLiteral("canvas"));
                        if (!canvas) { QCoreApplication::exit(1); return; }
                        // Diagnostic capture: preserve the same document, font caches,
                        // view and retained artwork while switching just overlays.
                        qputenv("OMAVECTOR_CANVAS_CPU_OVERLAYS", "1"); canvas->update();
                        afterPreview(window, [window, canvas, grab] {
                            bool ok = window->grabWindow().save(QString::fromLocal8Bit(grab) + ".cpu.png");
                            const auto rect = canvas->mapRectToScene(canvas->boundingRect()); const auto dpr = window->devicePixelRatio();
                            const QJsonObject details{{"canvas", QJsonObject::fromVariantMap(canvas->renderingStats())},
                                {"canvasRect", QJsonArray{rect.x()*dpr, rect.y()*dpr, rect.width()*dpr, rect.height()*dpr}}};
                            const auto bytes = QJsonDocument(details).toJson();
                            QSaveFile file(QString::fromLocal8Bit(grab) + ".cpu.json");
                            ok = file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit() && ok;
                            QCoreApplication::exit(ok ? 0 : 1);
                        });
                        return;
                    }
                    QCoreApplication::exit(saved ? 0 : 1); // captures bypass document-close prompts
                });
            });
        }
    }
    QTimer retryCheckpoint;
    retryCheckpoint.setInterval(1000);
    QObject::connect(&retryCheckpoint, &QTimer::timeout, &app, [&desktop] {
        if (desktop.checkpointForRendererRestart()) QCoreApplication::exit(QuickBackend::SoftwareRestart);
    });
    for (;;) {
        const int result = app.exec();
        if (result != QuickBackend::SoftwareRestart) return result;
        if (desktop.checkpointForRendererRestart()) return result;
        // Keep live documents and editors owned by this process until a safe
        // checkpoint succeeds. A failed write must not cause a lossy restart.
        if (!retryCheckpoint.isActive()) {
            qWarning("Software renderer restart is waiting for a successful session checkpoint; live work remains in memory.");
            retryCheckpoint.start();
        }
    }
}

int main(int argc, char *argv[]) {
    // Answer the version question before anything opens a window.
    for (int i = 1; i < argc; ++i) {
        if (!qstrcmp(argv[i], "--")) break;
        if (!qstrcmp(argv[i], "--version") || !qstrcmp(argv[i], "-V")) {
            std::printf("omavector %s\n", OMAVECTOR_VERSION);
            return 0;
        }
    }
    const int result = runApplication(argc, argv);
    // Destroy every window, backend, worker, IPC/session lock and application
    // before replacing the process. The next launch restores the checkpoint.
    if (result != QuickBackend::SoftwareRestart) return result;
    qputenv("_OMAVECTOR_RENDERER_RESTART", "1");
    return QuickBackend::restartSoftware(argc, argv);
}
