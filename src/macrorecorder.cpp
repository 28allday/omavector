#include "macrorecorder.h"
#include "backend.h"
#include "commandregistry.h"
#include "scriptlibrary.h"
#include <QJsonDocument>

MacroRecorder::MacroRecorder(Backend *backend) : QObject(backend), m_backend(backend) {
    auto attach = [this] {
        auto *doc = m_backend->document();
        doc->mainUndoStack()->beforePush = [this, doc](const QString &label) { if (doc == m_backend->document()) mutation(label); };
        disconnect(doc, nullptr, this, nullptr);
        connect(doc, &Document::changed, this, [this, doc] {
            if (doc == m_backend->document() && m_recording && !m_depth) unsupported(tr("an unrecorded document edit"));
        });
        connect(doc, &Document::isolationChanged, this, [this, doc] { if (doc == m_backend->document()) unsupported(tr("isolation editing")); });
    };
    attach(); connect(backend, &Backend::activeDocumentChanged, this, attach);
}

QVariantMap MacroRecorder::draft() const {
    if (!dirty()) return {};
    return {{"version", 1}, {"steps", m_steps}, {"inputCount", m_inputCount}, {"error", m_error}};
}
bool MacroRecorder::restoreDraft(const QVariantMap &value) {
    if (value.isEmpty()) return true;
    const auto steps = value.value("steps").toList();
    const int inputs = value.value("inputCount", -1).toInt();
    if (dirty() || value.value("steps").metaType() != QMetaType::fromType<QVariantList>() || value.value("version").toInt() != 1 || inputs < 0 || inputs > 100000 || steps.size() > 500 ||
        QJsonDocument::fromVariant(value).toJson().size() > 2 * 1024 * 1024) return false;
    for (const auto &step : steps) if (step.toMap().value("command").toString().isEmpty()) return false;
    m_recording = false; m_steps = steps; m_inputCount = inputs; m_error = value.value("error").toString();
    m_refs.clear(); m_pending.clear(); m_depth = 0; m_mutated = false; emit changed(); return true;
}

bool MacroRecorder::start() {
    if (dirty()) { m_error = tr("Save or discard the current recording first."); emit changed(); return false; }
    if (m_backend->nativeRunning() || m_backend->scriptRunning() || m_backend->document()->isolating() || !m_backend->selectedPart().isEmpty() || m_backend->editRangeLength() > 0) {
        m_error = tr("Finish scripts, isolation and text/part editing before recording."); emit changed(); return false;
    }
    m_error.clear(); m_refs.clear(); m_inputCount = m_backend->selectedCount();
    const auto ids = m_backend->selectedIds();
    for (int i = 0; i < ids.size(); ++i) m_refs[ids[i]] = QStringLiteral("input:%1").arg(i);
    m_recording = true; emit changed(); return true;
}
void MacroRecorder::stop() { if (m_recording) { m_recording = false; emit changed(); } }
void MacroRecorder::discard() { m_recording = false; m_steps.clear(); m_refs.clear(); m_error.clear(); m_inputCount = 0; emit changed(); }
void MacroRecorder::unsupported(const QString &label) {
    if (!m_recording) return;
    m_error = tr("Recording stopped before %1. Earlier steps are kept; this action was not recorded.").arg(label);
    m_recording = false; m_backend->setStatus(m_error); emit changed();
}
void MacroRecorder::mutation(const QString &label) {
    if (!m_recording) return;
    if (!m_depth) { unsupported(label); return; }
    m_mutated = true; m_pending["label"] = label;
}
bool MacroRecorder::begin(const QString &command, const QVariantList &args) {
    if (!m_recording) return false;
    if (m_depth) { ++m_depth; return true; }
    if (!CommandRegistry::recordable(command)) { unsupported(command); return false; }
    if (!m_backend->selectedPart().isEmpty() || m_backend->editRangeLength() > 0) { unsupported(tr("text-range or symbol-part editing")); return false; }
    QVariantList selection;
    for (const auto &id : m_backend->selectedIds()) {
        if (!m_refs.contains(id)) { unsupported(tr("editing objects outside the starting selection")); return false; }
        selection << m_refs[id];
    }
    const bool property = m_backend->metaObject()->indexOfProperty(command.toLatin1()) >= 0;
    m_pending = {{"command", command}, {"kind", property ? "set" : "call"}, {"args", CommandRegistry::plainValue(args)}, {"selection", selection}, {"label", command}};
    m_pending["stop"] = m_backend->selectedStop();
    m_pending["meshCorner"] = m_backend->selectedMeshCorner();
    m_pending["paragraph"] = m_backend->tabParagraph();
    // A custom pivot is relative to the current selection's bounds.
    if (command == "transformSelection" && m_backend->hasTransformPivot()) {
        const auto p = m_backend->transformPivot() - m_backend->selectionBounds().topLeft();
        m_pending["pivot"] = QVariantMap{{"x", p.x()}, {"y", p.y()}};
    }
    m_before = property ? m_backend->property(command.toLatin1()) : QVariant();
    m_mutated = false; m_depth = 1; return true;
}
void MacroRecorder::end() {
    if (--m_depth || !m_recording) return;
    // Properties may change drawing defaults with no selected artwork.
    if (!m_mutated && (m_pending["kind"] != "set" || m_before == m_backend->property(m_pending["command"].toString().toLatin1()))) return;
    QVariantList output;
    const auto ids = m_backend->selectedIds();
    for (int i = 0; i < ids.size(); ++i) {
        if (!m_refs.contains(ids[i])) m_refs[ids[i]] = QStringLiteral("step:%1:%2").arg(m_steps.size()).arg(i);
        output << m_refs[ids[i]];
    }
    m_pending["output"] = output;
    m_steps << m_pending;
    if (m_steps.size() > 500 || source().toUtf8().size() > 1024 * 1024) {
        m_steps.removeLast(); unsupported(tr("the 500-step / 1 MiB recording limit")); return;
    }
    emit changed();
}

QString MacroRecorder::source() const {
    const QString data = QString::fromUtf8(QJsonDocument::fromVariant(m_steps).toJson(QJsonDocument::Indented));
    return QStringLiteral("// OmaVector macro v1. Select %1 objects before running.\n(function () {\n"
        "  const input = backend.selectedIds;\n"
        "  if (input.length !== %1) throw new Error('This macro needs %1 selected objects.');\n"
        "  const refs = Object.create(null);\n"
        "  input.forEach((id, i) => refs['input:' + i] = id);\n"
        "  const steps = %2;\n"
        "  for (const step of steps) {\n"
        "    const selection = step.selection.map(ref => refs[ref]);\n"
        "    backend.selectIds(selection);\n"
        "    if (backend.selectedIds.length !== selection.length) throw new Error('Macro target is missing: ' + step.label);\n"
        "    backend.selectedStop = step.stop; backend.selectedMeshCorner = step.meshCorner; backend.tabParagraph = step.paragraph;\n"
        "    if (step.command === 'transformSelection') {\n"
        "      backend.clearTransformPivot();\n"
        "      if (step.pivot) { const b = backend.selectionBounds; backend.setTransformPivot({x: b.x + step.pivot.x, y: b.y + step.pivot.y}); }\n"
        "    }\n"
        "    const result = backend.executeCommand(step.command, step.args);\n"
        "    if (!result.ok) throw new Error(result.error);\n"
        "    const output = backend.selectedIds;\n"
        "    if (output.length !== step.output.length) throw new Error('Unexpected selection after ' + step.label);\n"
        "    step.output.forEach((ref, i) => refs[ref] = output[i]);\n"
        "  }\n"
        "})();\n").arg(m_inputCount).arg(data);
}
QVariantMap MacroRecorder::save(const QString &name) {
    if (m_recording || m_steps.isEmpty()) return {{"ok", false}, {"error", tr("Stop a non-empty recording before saving.")}};
    auto *library = qobject_cast<ScriptLibrary *>(m_backend->scriptLibrary());
    const auto result = library->save(QString(), name, source());
    if (result.value("ok").toBool()) discard();
    return result;
}
CommandScope::CommandScope(Backend *backend, const QString &command, const QVariantList &args) {
    auto *recorder = backend->macroRecorder();
    if (recorder && recorder->begin(command, args)) m_recorder = recorder;
}
CommandScope::~CommandScope() { if (m_recorder) m_recorder->end(); }
