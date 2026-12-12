#include "scripting.h"
#include "backend.h"
#include "commandregistry.h"
#include "macrorecorder.h"
#include <QFile>
#include <QFileInfo>
#include <QJSEngine>
#include <QJSValue>
#include <QHash>
#include <QThread>
#include <QEventLoop>
#include <QCoreApplication>
#include <QTimer>
#include <QJsonDocument>
#include <QElapsedTimer>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <mutex>

struct ScriptRunState {
    std::mutex mutex;
    QJSEngine *engine = nullptr;
    QString stopped;
    QString operationError; // backend thread only, while dispatching
    bool dispatching = false;
    bool workerStarting = false;
    Scripting::Limits limits;
    void interrupt(const QString &reason) {
        std::lock_guard<std::mutex> lock(mutex);
        if (stopped.isEmpty()) stopped = reason;
        if (engine) engine->setInterrupted(true); // Qt explicitly permits cross-thread interruption.
    }
    bool interrupted() { std::lock_guard<std::mutex> lock(mutex); return !stopped.isEmpty(); }
};
namespace { thread_local QHash<const Backend *, ScriptRunState *> activeRuns; }

bool Scripting::running(const Backend *backend) { return activeRuns.contains(backend); }
void Scripting::cancel(Backend *backend) {
    if (auto *state = activeRuns.value(backend)) state->interrupt(QStringLiteral("Script cancelled. Changes already made can be undone."));
}
bool Scripting::rejectOperation(Backend *backend, const QString &operation) {
    auto *state = activeRuns.value(backend);
    if (!state) return false;
    const QString error = QStringLiteral("%1 is unavailable during a script run.").arg(operation);
    if (state->dispatching) state->operationError = error;
    else backend->setStatus(error);
    return true;
}
bool Scripting::workerStartAllowed(const Backend *backend) {
    const auto *state = activeRuns.value(backend);
    return state && state->dispatching && state->workerStarting;
}
QVariantMap Scripting::nativeCall(Backend *backend, const QString &operation, const QVariantMap &options) {
    auto *state = activeRuns.value(backend);
    if (!state || !state->dispatching || state->interrupted()) return {};
    QEventLoop loop; bool done = false; QVariantMap result; QString failure;
    const bool exporting = operation == QLatin1String("export");
    QObject::connect(backend, &Backend::nativeFinished, &loop, [&](bool applied, const QString &error, bool cancelled) {
        if (exporting) return;
        done = true; failure = error; result["applied"] = applied;
        if (applied && operation == "trace") {
            const auto *node = backend->document()->find(backend->selectedIds().value(0));
            result["count"] = node ? node->childCount() : 0;
        }
        if (cancelled && failure.isEmpty()) failure = QStringLiteral("Artwork operation cancelled.");
        loop.quit();
    });
    QObject::connect(backend, &Backend::exportFinished, &loop, [&](const QStringList &files, const QString &error, bool cancelled) {
        if (!exporting) return;
        done = true; failure = error; result["files"] = files;
        if (cancelled && failure.isEmpty()) failure = QStringLiteral("Export cancelled.");
        loop.quit();
    });
    auto stop = [&] { if (exporting) backend->cancelExportQueue(); else backend->cancelNativeJob(); };
    QTimer interrupt; interrupt.setInterval(10);
    QObject::connect(&interrupt, &QTimer::timeout, &loop, [&] { if (state->interrupted() && !done) stop(); });
    bool started = false;
    {
        QScopedValueRollback<bool> permit(state->workerStarting, true);
        started = exporting ? backend->startExportJob(options) : backend->startNativeJob(operation, options);
    }
    if (!started) failure = QStringLiteral("Cannot start artwork processing while another operation or edit is active.");
    else {
        interrupt.start();
        if (!done) loop.exec();
        // Application shutdown may unwind a nested event loop. Kill the
        // worker and drain its completion before the script's undo group ends.
        if (!done) {
            state->interrupt(QStringLiteral("Script cancelled while the application is closing.")); stop();
            while (!done) { QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 10); QThread::msleep(1); }
        }
    }
    if (!failure.isEmpty()) state->operationError = failure;
    return result;
}
void ScriptHost::log(const QString &line) {
    if (m_output.size() >= 1000 || m_outputSize + line.size() > 128 * 1024) {
        if (m_state) m_state->interrupt(QStringLiteral("Script output limit reached (1,000 lines / 256 KiB)."));
        return;
    }
    m_output << line; m_outputSize += line.size();
}
QVariantMap ScriptBridge::dispatch(const QString &kind, const QString &name, const QVariantList &args) {
    if (++m_calls > m_state->limits.calls) m_state->interrupt(QStringLiteral("Script command limit reached (%1 calls).").arg(m_state->limits.calls));
    QVariantMap result{{"ok", false}, {"error", "Script interrupted."}};
    if (m_state->interrupted()) return result;
    QMetaObject::invokeMethod(m_backend, [&] {
        if (m_state->interrupted()) return;
        m_state->operationError.clear(); m_state->dispatching = true;
        result = CommandRegistry::invoke(m_backend, kind, name, args);
        m_state->dispatching = false;
        if (!m_state->operationError.isEmpty()) result = {{"ok", false}, {"error", m_state->operationError}};
    }, Qt::BlockingQueuedConnection);
    return result;
}
QVariantMap ScriptResult::toMap() const {
    return {{"ok", ok}, {"error", error}, {"line", line}, {"output", output}, {"value", value}};
}

ScriptResult Scripting::run(Backend *backend, const QString &source, const QString &name, const QStringList &args, Limits limits) {
    ScriptResult r;
    auto fail = [&](const QString &error) { r.ok = false; r.error = error; return r; };
    if (!backend) return fail(QStringLiteral("no backend"));
    if (backend->nativeRunning()) return fail(QStringLiteral("Finish or cancel the artwork operation before running scripts."));
    if (rejectOperation(backend, QStringLiteral("Nested script execution"))) return fail(QStringLiteral("Nested script execution is unavailable."));
    if (backend->document()->isolating()) return fail(QStringLiteral("Exit symbol, clip or pattern editing before running a script."));
    if (backend->macroRecorder()->recording()) return fail(QStringLiteral("Stop macro recording before running a script."));
    if (source.toUtf8().size() > 1024 * 1024) return fail(QStringLiteral("Script source exceeds the 1 MiB limit."));
    if (backend->thread() != QThread::currentThread()) return fail(QStringLiteral("Run scripts from the backend's owning thread."));
    ScriptRunState state; state.limits.timeMs = qBound(1, limits.timeMs, 86400000); state.limits.calls = qBound(1, limits.calls, 2147483647);
    const QString catalogue = QString::fromUtf8(QJsonDocument::fromVariant(CommandRegistry::entries(backend)).toJson(QJsonDocument::Compact));
    const QString bootstrap = QStringLiteral(
        "(function (bridge, entries) {\n"
        "  function request(kind, name, args) { const r = bridge.dispatch(kind, name, args); if (!r.ok) throw new Error(r.error); return r.value; }\n"
        "  const api = Object.create(null);\n"
        "  for (const e of entries) {\n"
        "    if (e.kind === 'call') api[e.name] = function (...args) { return request('call', e.name, args); };\n"
        "    else Object.defineProperty(api, e.name, {enumerable: true, get: function () { return request('get', e.name, []); },\n"
        "      set: function (v) { if (!e.writable) throw new Error('Read-only property: ' + e.name); request('set', e.name, [v]); }});\n"
        "  }\n"
        "  return Object.freeze(api);\n"
        "})(bridge, %1);\n").arg(catalogue);
    auto *stack = backend->document()->undoStack();
    activeRuns.insert(backend, &state);
    stack->beginMacro(QStringLiteral("Script: %1").arg(name.isEmpty() ? QStringLiteral("untitled") : QFileInfo(name).fileName()));
    emit backend->scriptRunningChanged();
    QEventLoop loop;
    QElapsedTimer elapsed; elapsed.start();
    QTimer timeout; timeout.setSingleShot(true);
    const QString timeLimit = QStringLiteral("Script time limit reached (%1 ms).").arg(state.limits.timeMs);
    QObject::connect(&timeout, &QTimer::timeout, &loop, [&] { state.interrupt(timeLimit); });
    timeout.start(state.limits.timeMs);
    auto *worker = QThread::create([&] {
        QJSEngine engine;
        {
            std::lock_guard<std::mutex> lock(state.mutex); state.engine = &engine;
            if (!state.stopped.isEmpty()) engine.setInterrupted(true);
        }
        ScriptHost host(args, name); host.setRunState(&state);
        ScriptBridge bridge(backend, &state);
        QJSEngine::setObjectOwnership(&host, QJSEngine::CppOwnership);
        QJSEngine::setObjectOwnership(&bridge, QJSEngine::CppOwnership);
        engine.globalObject().setProperty(QStringLiteral("bridge"), engine.newQObject(&bridge));
        engine.globalObject().setProperty(QStringLiteral("backend"), engine.evaluate(bootstrap, QStringLiteral("omavector-internal")));
        engine.globalObject().deleteProperty(QStringLiteral("bridge"));
        engine.globalObject().setProperty(QStringLiteral("host"), engine.newQObject(&host));
        engine.globalObject().setProperty(QStringLiteral("script"), engine.evaluate(QStringLiteral(
            "(function(host) { return Object.freeze({args: Object.freeze(Array.from(host.args)), path: host.path, log: function(line) { host.log(String(line)); }}); })(host)")));
        engine.globalObject().deleteProperty(QStringLiteral("host"));
        engine.installExtensions(QJSEngine::GarbageCollectionExtension);
        const QJSValue asString = engine.evaluate(QStringLiteral("(function(string) { return function(value) { try { return {ok: true, value: string(value)}; } catch (error) { return {ok: false, error: error}; } }; })(String)"), QStringLiteral("omavector-internal"));
        engine.evaluate(QStringLiteral(
            "function print() { var s = []; for (var i = 0; i < arguments.length; i++) { var a = arguments[i]; s.push(typeof a === 'object' && a !== null && !(a instanceof Array) && typeof a.objectName === 'undefined' ? JSON.stringify(a) : String(a)); } script.log(s.join(' ')); }\n"
            "var console = { log: print, info: print, warn: print, error: print };\n"));
        QStringList trace;
        QJSValue result = engine.evaluate(source, name.isEmpty() ? QStringLiteral("script") : name, 1, &trace);
        bool error = result.isError() || !trace.isEmpty();
        // Conversion can run user code, so it remains within the same limits,
        // lifecycle guard and undo group as evaluation.
        if (!error && !result.isUndefined()) {
            const QJSValue value = asString.call({result});
            if (value.isError()) { result = value; error = true; }
            else if (!value.property(QStringLiteral("ok")).toBool()) { result = value.property(QStringLiteral("error")); error = true; }
            else r.value = value.property(QStringLiteral("value")).toString();
        }
        if (error) {
            r.ok = false;
            r.error = result.isObject() ? result.property(QStringLiteral("message")).toString() : result.toString();
            if (r.error.isEmpty()) r.error = result.toString();
            r.line = result.isObject() ? result.property(QStringLiteral("lineNumber")).toInt() : 0;
            // A registry validation error originates in the bridge's helper;
            // report the caller's source line, not that helper's line number.
            const QString callStack = result.isObject() ? result.property(QStringLiteral("stack")).toString() : trace.join(QLatin1Char('\n'));
            const QRegularExpression location(QRegularExpression::escape(name.isEmpty() ? QStringLiteral("script") : name) + QStringLiteral(":(\\d+)(?::\\d+)?(?:\\n|$)"));
            const auto match = location.match(callStack);
            if (match.hasMatch()) r.line = match.captured(1).toInt();
            r.error = r.error.left(8192);
        }
        if (r.value.size() > 128 * 1024) { r.ok = false; r.value.clear(); r.error = QStringLiteral("Script result exceeds the 256 KiB limit."); }
        r.output = host.output();
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            if (!state.stopped.isEmpty()) { r.ok = false; r.error = state.stopped; r.value.clear(); r.line = 0; }
            state.engine = nullptr; // synchronize destruction with Stop / timeout
        }
    });
    QObject::connect(worker, &QThread::finished, &loop, &QEventLoop::quit);
    worker->start(); loop.exec();
    if (!worker->isFinished()) {
        // Application shutdown can unwind a nested event loop before the
        // worker finishes. Keep servicing queued bridge calls while stopping
        // it; a blocking wait here would deadlock their main-thread handoff.
        state.interrupt(QStringLiteral("Script cancelled while the application is closing."));
        while (!worker->isFinished()) {
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 10);
            worker->wait(1);
        }
    }
    worker->wait(); delete worker;
    timeout.stop();
    if (elapsed.elapsed() > state.limits.timeMs && r.ok) { r.ok = false; r.value.clear(); r.error = timeLimit; }
    r.timedOut = !r.ok && r.error == timeLimit;
    stack->endMacro();
    activeRuns.remove(backend);
    emit backend->scriptRunningChanged();
    backend->setStatus(r.ok ? QStringLiteral("Script %1 ran (%2 line%3 of output)").arg(QFileInfo(name).fileName().isEmpty() ? QStringLiteral("untitled") : QFileInfo(name).fileName()).arg(r.output.size()).arg(r.output.size() == 1 ? QString() : QStringLiteral("s"))
                           : QStringLiteral("Script error at line %1: %2").arg(r.line).arg(r.error));
    return r;
}
ScriptResult Scripting::runFile(Backend *backend, const QString &path, const QStringList &args) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) { ScriptResult r; r.ok = false; r.error = QStringLiteral("cannot read %1").arg(path); return r; }
    const auto data = f.read(1024 * 1024 + 1);
    if (data.size() > 1024 * 1024 || !f.atEnd()) { ScriptResult r; r.ok = false; r.error = QStringLiteral("Script source exceeds the 1 MiB limit."); return r; }
    return run(backend, QString::fromUtf8(data), path, args);
}
QStringList Scripting::commands(const Backend *backend) { return backend ? CommandRegistry::descriptions(backend) : QStringList(); }
