#include "backend.h"
#include <QKeySequence>
#include "core/commands.h"
#include "core/document.h"
#include "core/exporter.h"
#include "core/svgio.h"
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QSaveFile>
#include <QSettings>
#include <QUrl>
#include <algorithm>
#include <cmath>

// ── Colour Guide & Harmony Rules ─────────────────────────────────────────

void Backend::setShowColorGuide(bool show) {
    if (m_showColorGuide == show) return;
    m_showColorGuide = show;
    emit viewChanged();
}

static QColor hslShift(const QColor &base, qreal dhDeg, qreal satMul = 1.0, qreal lightDelta = 0.0) {
    float h = 0, s = 0, l = 0, a = 1;
    base.toHsl().getHslF(&h, &s, &l, &a);
    if (h < 0.f) h = 0.f;
    qreal nh = std::fmod(double(h) * 360.0 + dhDeg, 360.0);
    if (nh < 0.0) nh += 360.0;
    const float ns = std::clamp(float(s * satMul), 0.f, 1.f);
    const float nl = std::clamp(float(l + lightDelta), 0.05f, 0.95f);
    return QColor::fromHslF(float(nh / 360.0), ns, nl, 1.f).toRgb();
}

static QColor mixRgb(const QColor &a, const QColor &b, qreal t) {
    const qreal u = std::clamp<qreal>(t, 0.0, 1.0);
    return QColor::fromRgbF(
        a.redF() * (1.0 - u) + b.redF() * u,
        a.greenF() * (1.0 - u) + b.greenF() * u,
        a.blueF() * (1.0 - u) + b.blueF() * u,
        1.0);
}

QVariantMap Backend::colorHarmony(const QColor &baseIn, const QString &ruleIn, int tintSteps) const {
    const QColor base = baseIn.isValid() ? baseIn.toRgb() : QColor(0x3B, 0x82, 0xF6);
    const QString rule = ruleIn.trimmed().toLower();
    const int steps = std::clamp(tintSteps, 1, 8);

    QList<QColor> primary;
    if (rule == QLatin1String("complementary")) {
        primary << base << hslShift(base, 180.0);
    } else if (rule == QLatin1String("analogous")) {
        primary << hslShift(base, -30.0) << hslShift(base, -15.0) << base << hslShift(base, 15.0) << hslShift(base, 30.0);
    } else if (rule == QLatin1String("triadic")) {
        primary << base << hslShift(base, 120.0) << hslShift(base, 240.0);
    } else if (rule == QLatin1String("split-complementary") || rule == QLatin1String("split complementary")) {
        primary << base << hslShift(base, 150.0) << hslShift(base, 210.0);
    } else if (rule == QLatin1String("tetradic")) {
        primary << base << hslShift(base, 90.0) << hslShift(base, 180.0) << hslShift(base, 270.0);
    } else if (rule == QLatin1String("monochromatic")) {
        primary << hslShift(base, 0.0, 0.55, -0.22)
                << hslShift(base, 0.0, 0.80, -0.10)
                << base
                << hslShift(base, 0.0, 0.85, +0.12)
                << hslShift(base, 0.0, 0.55, +0.24);
    } else {
        primary << base << hslShift(base, 180.0);
    }

    QStringList hexList;
    QVariantList matrix;
    for (const QColor &c : primary) {
        const QString hex = c.name(QColor::HexRgb).toUpper();
        hexList << hex;
        QStringList tints, shades;
        for (int i = steps; i >= 1; --i) {
            const qreal f = qreal(i) / qreal(steps + 1);
            tints << mixRgb(c, QColor(Qt::white), f).name(QColor::HexRgb).toUpper();
        }
        for (int i = 1; i <= steps; ++i) {
            const qreal f = qreal(i) / qreal(steps + 1);
            shades << mixRgb(c, QColor(Qt::black), f).name(QColor::HexRgb).toUpper();
        }
        matrix << QVariantMap{
            {QStringLiteral("base"), hex},
            {QStringLiteral("tints"), tints},
            {QStringLiteral("shades"), shades}
        };
    }

    return {
        {QStringLiteral("base"), base.name(QColor::HexRgb).toUpper()},
        {QStringLiteral("rule"), rule},
        {QStringLiteral("colors"), hexList},
        {QStringLiteral("matrix"), matrix}
    };
}

int Backend::saveColorsToSwatches(const QStringList &hexColors, const QString &prefix) {
    if (!m_doc || hexColors.isEmpty()) return 0;
    QList<GlobalColor> next = m_doc->globalColors;
    const QString basePrefix = prefix.trimmed().isEmpty() ? QStringLiteral("Harmony") : prefix.trimmed();
    int added = 0;
    for (const QString &s : hexColors) {
        const QColor c(s.trimmed());
        if (!c.isValid()) continue;
        QString name = QStringLiteral("%1 %2").arg(basePrefix, c.name(QColor::HexRgb).toUpper());
        int suffix = 1;
        auto exists = [&](const QString &candidate) {
            for (const GlobalColor &gc : next) if (gc.name == candidate) return true;
            return false;
        };
        while (exists(name)) name = QStringLiteral("%1 %2 (%3)").arg(basePrefix, c.name(QColor::HexRgb).toUpper()).arg(++suffix);
        next << GlobalColor{name, c};
        ++added;
    }
    if (added == 0) return 0;
    m_doc->undoStack()->push(new SetGlobalColorsCommand(m_doc, next, QStringLiteral("Save Harmony Swatches")));
    setStatus(tr("Saved %1 colour(s) to Global Colours").arg(added));
    return added;
}

// ── Multi-Column Area Type & OpenType Reset ──────────────────────────────

int Backend::selectionTextColumns() const {
    for (const Node *n : selectedNodes())
        if (n->type == NodeType::Text) return std::clamp(n->text.columns, 1, 12);
    return 1;
}

void Backend::setSelectionTextColumns(int cols) {
    const int clamped = std::clamp(cols, 1, 12);
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || n->type != NodeType::Text) continue;
        if (n->text.columns == clamped) continue;
        NodeProps after = n->props();
        after.text.columns = clamped;
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Text Columns")));
    setStatus(tr("Set area text to %1 column(s)").arg(clamped));
}

qreal Backend::selectionTextColumnGutter() const {
    for (const Node *n : selectedNodes())
        if (n->type == NodeType::Text) return n->text.columnGutter;
    return 16.0;
}

void Backend::setSelectionTextColumnGutter(qreal gutter) {
    const qreal clamped = std::clamp<qreal>(gutter, 0.0, 500.0);
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || n->type != NodeType::Text) continue;
        if (std::abs(n->text.columnGutter - clamped) < 1e-6) continue;
        NodeProps after = n->props();
        after.text.columnGutter = clamped;
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Column Gutter")));
}

bool Backend::selectionTextAutoSize() const {
    for (const Node *n : selectedNodes())
        if (n->type == NodeType::Text) return n->text.autoSize;
    return false;
}

void Backend::setSelectionTextAutoSize(bool autoSize) {
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || n->type != NodeType::Text) continue;
        if (n->text.autoSize == autoSize) continue;
        NodeProps after = n->props();
        after.text.autoSize = autoSize;
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, autoSize ? QStringLiteral("Enable Area Auto-Size") : QStringLiteral("Disable Area Auto-Size")));
}

void Backend::resetSelectionFeatures() {
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || n->type != NodeType::Text) continue;
        if (n->text.features.isEmpty()) continue;
        NodeProps after = n->props();
        after.text.features.clear();
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Reset OpenType Features")));
    setStatus(tr("Reset OpenType features to font defaults"));
}

// ── Customizable Keyboard Shortcuts ──────────────────────────────────────

static void ensureShortcutsLoaded(bool &loaded, QVariantMap &map) {
    if (loaded) return;
    loaded = true;
    QSettings st;
    st.beginGroup(QStringLiteral("customShortcuts"));
    for (const QString &k : st.childKeys()) {
        const QString v = st.value(k).toString().trimmed();
        if (!v.isEmpty()) map.insert(k, v);
    }
    st.endGroup();
}

QVariantMap Backend::customShortcuts() const {
    ensureShortcutsLoaded(m_shortcutsLoaded, m_customShortcuts);
    return m_customShortcuts;
}

QString Backend::shortcutFor(const QString &actionId, const QString &fallback) const {
    ensureShortcutsLoaded(m_shortcutsLoaded, m_customShortcuts);
    const QString custom = m_customShortcuts.value(actionId).toString().trimmed();
    return custom.isEmpty() ? fallback : custom;
}

void Backend::setCustomShortcut(const QString &actionId, const QString &sequence) {
    const QString key = actionId.trimmed();
    if (key.isEmpty()) return;
    ensureShortcutsLoaded(m_shortcutsLoaded, m_customShortcuts);
    const QString clean = sequence.trimmed();
    // "None" removes a tool's key; anything else must be a key sequence Qt can read.
    if (!clean.isEmpty() && clean != QLatin1String("None") && QKeySequence(clean, QKeySequence::PortableText).toString(QKeySequence::PortableText).isEmpty()) {
        setStatus(tr("\"%1\" is not a key").arg(clean));
        return;
    }
    QSettings st;
    st.beginGroup(QStringLiteral("customShortcuts"));
    if (clean.isEmpty()) {
        m_customShortcuts.remove(key);
        st.remove(key);
    } else {
        m_customShortcuts.insert(key, clean);
        st.setValue(key, clean);
    }
    st.endGroup();
    emit prefsChanged();
    setStatus(clean.isEmpty() ? tr("Shortcut reset for %1").arg(key) : tr("Shortcut for %1 set to %2").arg(key, clean));
}

void Backend::resetCustomShortcuts() {
    m_shortcutsLoaded = true;
    m_customShortcuts.clear();
    QSettings st;
    st.remove(QStringLiteral("customShortcuts"));
    emit prefsChanged();
    setStatus(tr("All custom keyboard shortcuts reset to defaults"));
}

QString Backend::shortcutConflict(const QString &actionId, const QString &sequence, const QVariantList &defaults) const {
    const QString seq = sequence.trimmed().toUpper();
    if (seq.isEmpty()) return QString();
    ensureShortcutsLoaded(m_shortcutsLoaded, m_customShortcuts);
    for (auto it = m_customShortcuts.cbegin(); it != m_customShortcuts.cend(); ++it) {
        if (it.key() != actionId && it.value().toString().trimmed().toUpper() == seq)
            return it.key();
    }
    for (const QVariant &v : defaults) {
        const QVariantMap row = v.toMap();
        const QString id = row.value(QStringLiteral("id")).toString();
        if (id.isEmpty() || id == actionId) continue;
        const QString effective = shortcutFor(id, row.value(QStringLiteral("defaultSeq")).toString()).trimmed().toUpper();
        if (effective == seq) return row.value(QStringLiteral("label"), id).toString();
    }
    return QString();
}

// ── Path-Guide Snapping ──────────────────────────────────────────────────

bool Backend::selectionIsGuide() const {
    for (const Node *n : selectedNodes())
        if (n && n->isGuide) return true;
    return false;
}

bool Backend::canMakePathGuides() const {
    for (const Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || n->isGuide) continue;
        if (n->isShape()) return true;
    }
    return false;
}

void Backend::makePathGuides() {
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || n->isGuide || !n->isShape()) continue;
        NodeProps after = n->props();
        after.isGuide = true;
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Make Path Guides")));
    if (!m_doc->guidesVisible) setGuidesVisible(true);
    setStatus(tr("Converted %1 object(s) to non-printing path guides").arg(changes.size()));
}

void Backend::releasePathGuides() {
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || !n->isGuide) continue;
        NodeProps after = n->props();
        after.isGuide = false;
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Release Path Guides")));
    setStatus(tr("Released %1 path guide(s) back to normal artwork").arg(changes.size()));
}

// ── Pattern Editing Brick / Hex Tiling ───────────────────────────────────

QString Backend::editingPatternTileType() const {
    if (!m_doc || m_editPattern.isEmpty() || !m_doc->patterns.contains(m_editPattern))
        return QStringLiteral("grid");
    const QString t = m_doc->patterns.value(m_editPattern).tileType;
    return t.isEmpty() ? QStringLiteral("grid") : t;
}

qreal Backend::editingPatternBrickOffset() const {
    if (!m_doc || m_editPattern.isEmpty() || !m_doc->patterns.contains(m_editPattern))
        return 0.5;
    return m_doc->patterns.value(m_editPattern).brickOffset;
}

void Backend::setEditingPatternTiling(const QString &tileTypeIn, qreal brickOffset) {
    if (!m_doc || m_editPattern.isEmpty() || !m_doc->patterns.contains(m_editPattern)) return;
    const QString norm = (tileTypeIn == QLatin1String("brick-row") || tileTypeIn == QLatin1String("brick-col")
                          || tileTypeIn == QLatin1String("hex-row") || tileTypeIn == QLatin1String("hex-col"))
        ? tileTypeIn : QString();
    const qreal clampedOff = std::clamp<qreal>(brickOffset, 0.0, 1.0);
    PatternDef &def = m_doc->patterns[m_editPattern];
    if (def.tileType == norm && std::abs(def.brickOffset - clampedOff) < 1e-6) return;
    def.tileType = norm;
    def.brickOffset = clampedOff;
    def.revision = PatternDef::nextRevision();
    emit symbolEditChanged();
    emit sceneChanged();
}

// ── Data-Driven Variables ────────────────────────────────────────────────

static QList<QStringList> parseCsvTable(const QString &csv) {
    QList<QStringList> rows;
    QStringList row;
    QString cell;
    bool inQuotes = false;
    const qsizetype n = csv.size();
    for (qsizetype i = 0; i < n; ++i) {
        const QChar ch = csv.at(i);
        if (inQuotes) {
            if (ch == QLatin1Char('"')) {
                if (i + 1 < n && csv.at(i + 1) == QLatin1Char('"')) { cell += QLatin1Char('"'); ++i; }
                else inQuotes = false;
            } else {
                cell += ch;
            }
        } else {
            if (ch == QLatin1Char('"')) inQuotes = true;
            else if (ch == QLatin1Char(',')) { row << cell.trimmed(); cell.clear(); }
            else if (ch == QLatin1Char('\r')) continue;
            else if (ch == QLatin1Char('\n')) {
                row << cell.trimmed(); cell.clear();
                bool nonEmpty = false;
                for (const QString &c : row) if (!c.isEmpty()) { nonEmpty = true; break; }
                if (nonEmpty) rows << row;
                row.clear();
            } else {
                cell += ch;
            }
        }
    }
    if (!cell.isEmpty() || !row.isEmpty()) {
        row << cell.trimmed();
        bool nonEmpty = false;
        for (const QString &c : row) if (!c.isEmpty()) { nonEmpty = true; break; }
        if (nonEmpty) rows << row;
    }
    return rows;
}

QString Backend::variablesCsv() const {
    return m_doc ? m_doc->variablesCsv : QString();
}

// The table is saved as XML text, which cannot carry control characters.
static QString xmlSafeCsv(const QString &in) {
    QString out;
    out.reserve(in.size());
    for (qsizetype i = 0; i < in.size(); ++i) {
        const QChar c = in[i];
        if (c.unicode() < 0x20 && c != QLatin1Char('\t') && c != QLatin1Char('\n') && c != QLatin1Char('\r')) continue;
        if (c.unicode() >= 0xFFFE) continue;
        if (c.isHighSurrogate() && (i + 1 >= in.size() || !in[i + 1].isLowSurrogate())) continue;
        if (c.isLowSurrogate() && (i == 0 || !in[i - 1].isHighSurrogate())) continue;
        out += c;
    }
    return out;
}

void Backend::setVariablesCsv(const QString &csvIn) {
    const QString csv = xmlSafeCsv(csvIn);
    if (!m_doc || m_doc->variablesCsv == csv) return;
    m_doc->undoStack()->push(new SetVariablesCsvCommand(m_doc, m_doc->variablesCsv, csv, tr("Edit Variables")));
    m_activeVariableRow = variableRowCount() > 0 ? std::clamp(m_activeVariableRow, -1, variableRowCount() - 1) : -1;
    m_doc->notifyStructureChanged();
}

QStringList Backend::variableColumns() const {
    if (!m_doc || m_doc->variablesCsv.trimmed().isEmpty()) return {};
    const auto table = parseCsvTable(m_doc->variablesCsv);
    return table.isEmpty() ? QStringList{} : table.first();
}

int Backend::variableRowCount() const {
    if (!m_doc || m_doc->variablesCsv.trimmed().isEmpty()) return 0;
    const auto table = parseCsvTable(m_doc->variablesCsv);
    return std::max(0, int(table.size()) - 1);
}

QString Backend::selectionVariableBinding() const {
    for (const Node *n : selectedNodes())
        if (n && !n->variableBinding.isEmpty()) return n->variableBinding;
    return QString();
}

void Backend::bindSelectionVariable(const QString &column) {
    const QString col = column.trimmed();
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || n->variableBinding == col) continue;
        NodeProps after = n->props();
        after.variableBinding = col;
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Bind Variable")));
    setStatus(col.isEmpty() ? tr("Unbound variable") : tr("Bound selection to variable “%1”").arg(col));
}

void Backend::unbindSelectionVariable() {
    bindSelectionVariable(QString());
}

QVariantList Backend::variableBindingsSummary() const {
    QVariantList out;
    if (!m_doc || !m_doc->root()) return out;
    std::vector<Node *> all;
    m_doc->root()->collect(all);
    for (const Node *n : all) {
        if (!n || n->variableBinding.isEmpty()) continue;
        out << QVariantMap{
            {QStringLiteral("id"), n->id},
            {QStringLiteral("name"), n->name.isEmpty() ? n->id : n->name},
            {QStringLiteral("column"), n->variableBinding},
            {QStringLiteral("kind"), n->type == NodeType::Text ? QStringLiteral("Text")
                                    : n->type == NodeType::Image ? QStringLiteral("Image")
                                    : QStringLiteral("Visibility")}
        };
    }
    return out;
}

static QList<SetManyPropsCommand::Change> computeVariableRowChanges(Document *doc, const QStringList &headers, const QStringList &rowValues) {
    QList<SetManyPropsCommand::Change> changes;
    if (!doc || !doc->root()) return changes;
    QMap<QString, QString> vals;
    for (int i = 0; i < headers.size(); ++i)
        vals.insert(headers[i], i < rowValues.size() ? rowValues[i] : QString());

    std::vector<Node *> all;
    doc->root()->collect(all);
    for (Node *n : all) {
        if (!n || n->variableBinding.isEmpty() || !vals.contains(n->variableBinding)) continue;
        const QString v = vals.value(n->variableBinding);
        NodeProps after = n->props();
        bool changed = false;
        if (n->type == NodeType::Text) {
            if (after.text.text != v) { after.text.replaceText(v); changed = true; }
        } else if (n->type == NodeType::Image) {
            if (!v.isEmpty() && after.href != v) { after.href = v; changed = true; }
        } else {
            const QString low = v.trimmed().toLower();
            const bool vis = !(low == QLatin1String("0") || low == QLatin1String("false") || low == QLatin1String("no") || low == QLatin1String("off") || low.isEmpty());
            if (after.visible != vis) { after.visible = vis; changed = true; }
        }
        if (changed) changes.append({n->id, n->props(), after});
    }
    return changes;
}

bool Backend::applyVariableRow(int rowIndex) {
    if (!m_doc) return false;
    const auto table = parseCsvTable(m_doc->variablesCsv);
    if (table.size() < 2 || rowIndex < 0 || rowIndex + 1 >= table.size()) return false;
    const auto changes = computeVariableRowChanges(m_doc, table.first(), table.at(rowIndex + 1));
    m_activeVariableRow = rowIndex;
    if (!changes.isEmpty())
        m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Apply Data Row %1").arg(rowIndex + 1)));
    else
        m_doc->notifyStructureChanged();
    setStatus(tr("Applied data row %1 of %2").arg(rowIndex + 1).arg(table.size() - 1));
    return true;
}

QVariantMap Backend::batchExportVariables(const QUrl &folderUrl, const QString &formatIn) {
    QVariantMap result{{QStringLiteral("exported"), 0}, {QStringLiteral("error"), QString()}, {QStringLiteral("files"), QStringList{}}};
    if (!m_doc) { result[QStringLiteral("error")] = tr("No active document"); return result; }
    const QString folder = folderUrl.isLocalFile() ? folderUrl.toLocalFile() : folderUrl.toString();
    QDir dir(folder);
    if (folder.isEmpty() || (!dir.exists() && !dir.mkpath(QStringLiteral(".")))) {
        result[QStringLiteral("error")] = tr("Cannot access export folder: %1").arg(folder);
        return result;
    }
    const auto table = parseCsvTable(m_doc->variablesCsv);
    if (table.size() < 2) {
        result[QStringLiteral("error")] = tr("Add at least one data row to export.");
        return result;
    }
    const QString fmt = formatIn.trimmed().toLower() == QLatin1String("svg") ? QStringLiteral("svg") : QStringLiteral("png");
    const QRectF area = !m_doc->artboards.isEmpty() ? m_doc->artboards.first().rect
        : (m_doc->root() && m_doc->root()->worldBounds().isValid() ? m_doc->root()->worldBounds() : QRectF(0, 0, 800, 600));
    // One file per row: a pasted sheet must not fill the disk.
    constexpr int kMaxBatchRows = 1000;
    if (table.size() - 1 > kMaxBatchRows) {
        result[QStringLiteral("error")] = tr("Batch export writes at most %1 data rows; this table has %2.").arg(kMaxBatchRows).arg(table.size() - 1);
        return result;
    }
    // "poster.svg" names its variants "poster_001.png", not "poster.svg_001.png".
    QString baseTitle = QFileInfo(m_doc->title()).completeBaseName();
    if (baseTitle.isEmpty()) baseTitle = QStringLiteral("variant");
    QStringList files;

    // Clone the document via SVG so we never mutate the user's open document or undo stack during batch export.
    const QByteArray snapshotSvg = m_doc->toSvg().toUtf8();
    Document scratch;
    QString loadErr;
    if (!scratch.fromSvg(snapshotSvg, &loadErr)) {
        result[QStringLiteral("error")] = loadErr;
        return result;
    }
    scratch.filePath = m_doc->filePath;
    scratch.assetBaseDir = m_doc->assetBaseDir;

    for (int row = 0; row + 1 < table.size(); ++row) {
        const auto changes = computeVariableRowChanges(&scratch, table.first(), table.at(row + 1));
        for (const auto &ch : changes) {
            if (Node *n = scratch.find(ch.id)) n->setProps(ch.after);
        }
        const QString outPath = dir.filePath(QStringLiteral("%1_%2.%3").arg(baseTitle).arg(row + 1, 3, 10, QLatin1Char('0')).arg(fmt));
        if (fmt == QLatin1String("svg")) {
            QFile f(outPath);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                result[QStringLiteral("error")] = tr("Cannot write %1").arg(outPath);
                return result;
            }
            f.write(scratch.toSvg().toUtf8());
        } else {
            const QImage img = Exporter::renderArea(scratch, area, 1.0, Qt::transparent, true);
            QString err;
            if (!Exporter::writeImage(img, outPath, 92, &err)) {
                result[QStringLiteral("error")] = err;
                return result;
            }
        }
        files << outPath;
    }
    result[QStringLiteral("exported")] = files.size();
    result[QStringLiteral("files")] = files;
    setStatus(tr("Batch exported %1 data-driven %2 file(s)").arg(files.size()).arg(fmt.toUpper()));
    return result;
}

// ── Unembedding Images & External Links ──────────────────────────────────

QVariantList Backend::embeddedImages() const {
    QVariantList out;
    if (!m_doc || !m_doc->root()) return out;
    std::vector<Node *> all;
    m_doc->root()->collect(all);
    for (const Node *n : all) {
        if (!n || n->type != NodeType::Image) continue;
        if (!n->href.startsWith(QLatin1String("data:"), Qt::CaseInsensitive)) continue;
        const qsizetype comma = n->href.indexOf(QLatin1Char(','));
        if (comma < 0) continue;
        const QString header = n->href.left(comma).toLower();
        QString ext = QStringLiteral("png");
        if (header.contains(QLatin1String("image/jpeg")) || header.contains(QLatin1String("image/jpg"))) ext = QStringLiteral("jpg");
        else if (header.contains(QLatin1String("image/webp"))) ext = QStringLiteral("webp");
        else if (header.contains(QLatin1String("image/svg+xml"))) ext = QStringLiteral("svg");
        else if (header.contains(QLatin1String("image/gif"))) ext = QStringLiteral("gif");
        const qsizetype payloadBytes = (n->href.size() - comma - 1) * 3 / 4;
        out << QVariantMap{
            {QStringLiteral("id"), n->id},
            {QStringLiteral("name"), n->name.isEmpty() ? n->id : n->name},
            {QStringLiteral("format"), ext.toUpper()},
            {QStringLiteral("ext"), ext},
            {QStringLiteral("bytes"), qint64(payloadBytes)}
        };
    }
    return out;
}

bool Backend::unembedImage(const QString &nodeId, const QUrl &destUrl) {
    if (!m_doc) return false;
    Node *n = m_doc->find(nodeId);
    if (!n || n->type != NodeType::Image || !n->href.startsWith(QLatin1String("data:"), Qt::CaseInsensitive)) return false;
    const qsizetype comma = n->href.indexOf(QLatin1Char(','));
    if (comma < 0) return false;
    const QString header = n->href.left(comma);
    const QByteArray payload = header.contains(QLatin1String(";base64"), Qt::CaseInsensitive)
        ? QByteArray::fromBase64(n->href.mid(comma + 1).toLatin1())
        : QUrl::fromPercentEncoding(n->href.mid(comma + 1).toUtf8()).toUtf8();
    if (payload.isEmpty()) return false;

    QString outPath = destUrl.isLocalFile() ? destUrl.toLocalFile() : destUrl.toString();
    if (outPath.isEmpty()) return false;
    // The bytes are written as they are, so the name must say what they are.
    const QString lowHeader = header.toLower();
    QString ext = QStringLiteral("png");
    if (lowHeader.contains(QLatin1String("image/jpeg")) || lowHeader.contains(QLatin1String("image/jpg"))) ext = QStringLiteral("jpg");
    else if (lowHeader.contains(QLatin1String("image/webp"))) ext = QStringLiteral("webp");
    else if (lowHeader.contains(QLatin1String("image/svg+xml"))) ext = QStringLiteral("svg");
    else if (lowHeader.contains(QLatin1String("image/gif"))) ext = QStringLiteral("gif");
    const QString suffix = QFileInfo(outPath).suffix().toLower();
    if (suffix != ext && !(ext == QLatin1String("jpg") && suffix == QLatin1String("jpeg"))) {
        outPath += QLatin1Char('.') + ext;
        // The file dialog only asked about the name it was given.
        if (QFileInfo::exists(outPath)) {
            emit error(tr("%1 already exists. Choose another name.").arg(QFileInfo(outPath).fileName()));
            return false;
        }
    }
    QSaveFile f(outPath);
    if (!f.open(QIODevice::WriteOnly)) {
        emit error(tr("Cannot write unembedded image to %1").arg(outPath));
        return false;
    }
    if (f.write(payload) != payload.size() || !f.commit()) {
        f.cancelWriting();
        emit error(tr("Failed writing complete image to %1").arg(outPath));
        return false;
    }

    NodeProps after = n->props();
    after.href = QUrl::fromLocalFile(QFileInfo(outPath).absoluteFilePath()).toString();
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, n->id, n->props(), after, QStringLiteral("Unembed Image")));
    setStatus(tr("Unembedded image to %1").arg(QFileInfo(outPath).fileName()));
    return true;
}

bool Backend::editOriginalResource(const QString &path) {
    const QString local = m_doc ? m_doc->imagePath(path) : path;
    const QString target = !local.isEmpty() ? local : path;
    if (target.isEmpty() || !QFileInfo::exists(target)) {
        emit error(tr("Linked file does not exist on disk."));
        return false;
    }
    // The path comes from the document. Hand the desktop only something
    // that really is an image, whatever its name says.
    QImageReader reader(target);
    reader.setDecideFormatFromContent(true);
    if (!QFileInfo(target).isFile() || !reader.canRead()) {
        emit error(tr("The linked file is not an image, so it was not opened."));
        return false;
    }
    return QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(target).absoluteFilePath()));
}

bool Backend::revealResourceFolder(const QString &path) {
    const QString local = m_doc ? m_doc->imagePath(path) : path;
    const QString target = !local.isEmpty() ? local : path;
    const QFileInfo fi(target);
    if (!fi.exists()) {
        emit error(tr("Linked file folder does not exist on disk."));
        return false;
    }
    return QDesktopServices::openUrl(QUrl::fromLocalFile(fi.absolutePath()));
}
