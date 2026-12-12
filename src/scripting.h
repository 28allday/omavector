// Script API: JavaScript over the backend's command set — the
// same invokables the interface calls — through a worker QJSEngine and a
// typed value bridge to the backend's owning thread. No direct Qt/network
// globals; backend commands can still read/write files. Runs have limits,
// cancellation and one undo step. Used by the CLI and script library.
#pragma once
#include <QObject>
#include <QStringList>
#include <QVariantMap>

class Backend;
class QJSEngine;
struct ScriptRunState;

// The `script` global: arguments, the file's path, and the output sink
// `print(...)` writes to.
class ScriptHost : public QObject {
    Q_OBJECT
    Q_PROPERTY(QStringList args READ args CONSTANT)
    Q_PROPERTY(QString path READ path CONSTANT)
public:
    explicit ScriptHost(const QStringList &args, const QString &path, QObject *parent = nullptr) : QObject(parent), m_args(args), m_path(path) {}
    QStringList args() const { return m_args; }
    QString path() const { return m_path; }
    Q_INVOKABLE void log(const QString &line);
    void setRunState(ScriptRunState *state) { m_state = state; }
    QStringList output() const { return m_output; }
private:
    QStringList m_args, m_output;
    QString m_path;
    qsizetype m_outputSize = 0;
    ScriptRunState *m_state = nullptr;
};

// Lives with the worker's engine. All backend access is marshalled to its
// owning thread, returning values only (never QObject/QJSValue handles).
class ScriptBridge : public QObject {
    Q_OBJECT
public:
    ScriptBridge(Backend *backend, ScriptRunState *state) : m_backend(backend), m_state(state) {}
    Q_INVOKABLE QVariantMap dispatch(const QString &kind, const QString &name, const QVariantList &args);
private:
    Backend *m_backend;
    ScriptRunState *m_state;
    int m_calls = 0;
};

struct ScriptResult {
    bool ok = true;
    QString error;      // message when !ok
    int line = 0;       // line of the error, 0 = none
    QStringList output; // every print() line, in order
    QString value;      // the script's completion value, as text
    bool timedOut = false; // stopped by its time limit
    QVariantMap toMap() const;
};

namespace Scripting {
struct Limits { int timeMs = 10000; int calls = 10000; };
bool running(const Backend *backend);
void cancel(Backend *backend);
// Only the typed synchronous script call may start its supervised worker.
bool workerStartAllowed(const Backend *backend);
QVariantMap nativeCall(Backend *backend, const QString &operation, const QVariantMap &options);
// Raise a JavaScript error when an operation would replace a running script's
// document/undo stack or re-enter the evaluator. False outside a script.
bool rejectOperation(Backend *backend, const QString &operation);
ScriptResult run(Backend *backend, const QString &source, const QString &name, const QStringList &args = {}, Limits limits = {});
ScriptResult runFile(Backend *backend, const QString &path, const QStringList &args = {});
// Every backend command a script can call, as "name(type arg, …)" lines.
QStringList commands(const Backend *backend);
}
