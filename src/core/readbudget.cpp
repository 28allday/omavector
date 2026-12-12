#include "readbudget.h"
#include <cstdio>
#include <ctime>
#include <QElapsedTimer>
#include <QCoreApplication>
#include <QXmlStreamReader>
#include <QList>
#include <stdexcept>
#include <algorithm>
#include <limits>
#include <iterator>
namespace {
thread_local ReadBudget *active = nullptr;
// Checkpoints run for every XML token and drawing step. Reading both precise
// clocks each time is costly, so they are read
// only when the coarse clock (one memory read, a few ms per tick) has moved
// since the last time. A new budget forces the next check, so a deadline
// that has already passed is still seen at once.
thread_local qint64 lastTick = -1;
bool clockMoved() {
#ifdef CLOCK_MONOTONIC_COARSE
    timespec now;
    if (clock_gettime(CLOCK_MONOTONIC_COARSE, &now) != 0) return true;
    const qint64 tick = qint64(now.tv_sec) * 1000000000 + now.tv_nsec;
    if (tick == lastTick) return false;
    lastTick = tick;
#endif
    return true;
}
}
ReadBudget::ReadBudget(const std::atomic_bool *cancel, int ms) : previous(active), cancelled(cancel), timeout(ms) { active = this; timer.start(); lastTick = -1; }
ReadBudget::~ReadBudget() { active = previous; }
void ReadBudget::checkpoint() {
    if (active && active->cancelled && active->cancelled->load()) throw std::runtime_error("Opening cancelled.");
    const bool timed = clockMoved();
    if (timed && active && active->timer.elapsed() > active->timeout) throw std::runtime_error("Document preparation exceeded its time limit.");
    // Rendering during a trial native read must honour its shorter deadline
    // too; otherwise verification can exhaust the saved fallback's reserve.
    ImportBudget::conversionCheckpoint(timed);
}
ReadBudget::XmlPart ReadBudget::xmlPart(QStringView name, QStringView ns, XmlPart parent) {
    if (ns != QLatin1String("http://www.w3.org/2000/svg")) return XmlPart::Other;
    if (name == QLatin1String("meshgradient") || name == QLatin1String("meshGradient")) return XmlPart::Gradient;
    if (name == QLatin1String("linearGradient") || name == QLatin1String("radialGradient")) return XmlPart::ColourGradient;
    if (parent == XmlPart::ColourGradient && name == QLatin1String("stop")) return XmlPart::Stop;
    if (parent == XmlPart::Gradient && name == QLatin1String("meshrow")) return XmlPart::Row;
    if (parent == XmlPart::Row && name == QLatin1String("meshpatch")) return XmlPart::Patch;
    if (parent == XmlPart::Patch && name == QLatin1String("stop")) return XmlPart::Stop;
    return XmlPart::Other;
}
ReadBudget::NodeScope::NodeScope(XmlPart part) : budget(active) {
    checkpoint();
    if (budget) {
        const bool paint = part == XmlPart::Row || part == XmlPart::Patch || part == XmlPart::Stop;
        if (budget->depth >= 128 || (!paint && budget->nodes >= ElementLimit))
            throw std::runtime_error("The decoded artwork exceeds its nesting or object limit.");
        if (paint && budget->paintNodes >= 1000000)
            throw std::runtime_error("The decoded artwork exceeds 1,000,000 gradient control elements.");
        ++budget->depth;
        if (paint) ++budget->paintNodes; else ++budget->nodes;
    }
}
ReadBudget::NodeScope::~NodeScope(){if(budget)--budget->depth;}
ReadBudget::Memory::Memory(qint64 count, const char *what) : budget(active), bytes(count) {
    checkpoint();
    if (budget) {
        if (bytes < 0 || bytes > 256LL*1024*1024-budget->temporaryBytes)
            throw MemoryLimit(QStringLiteral("Rendering exceeds the 256 MiB temporary-buffer limit (%1 MiB for %2).")
                .arg(QString::number(double(bytes) / (1024 * 1024), 'f', 0), QLatin1String(what ? what : "a drawing buffer")).toStdString());
        budget->temporaryBytes += bytes;
    }
}
ReadBudget::Memory::~Memory() { if(budget)budget->temporaryBytes-=bytes; }
bool ReadBudget::validate(const QByteArray &data, QString *error) {
    auto fail = [&](const QString &s) { if (error) *error=s; return false; };
    if (data.isEmpty() || data.size() > 448LL*1024*1024) return fail("The prepared document exceeds 448 MiB.");
    QXmlStreamReader xml(data); int depth=0, elements=0, paintElements=0;
    // Gradient stops and mesh controls describe paint, not document objects.
    // Keep their own finite budget so detailed gradients do not consume the
    // ordinary-element allowance. Only actual SVG paint hierarchies qualify.
    QList<XmlPart> ancestry;
    while (!xml.atEnd()) {
        checkpoint(); xml.readNext();
        if (xml.isStartElement()) {
            const auto part = xmlPart(xml.name(), xml.namespaceUri(), ancestry.isEmpty() ? XmlPart::Other : ancestry.last());
            if (++depth > 128) return fail("The document exceeds 128 nested groups.");
            if (part==XmlPart::Row || part==XmlPart::Patch || part==XmlPart::Stop) {
                if (++paintElements>1000000) return fail("The document exceeds 1,000,000 gradient control elements.");
            } else if (++elements>ElementLimit) return fail(QStringLiteral("The document exceeds %1 elements.").arg(ElementLimit));
            ancestry.append(part);
            for (const auto &attr : xml.attributes()) {
                const auto limit = (attr.name()==QLatin1String("d") || attr.name()==QLatin1String("points")) ? 4LL*1024*1024 : 64LL*1024*1024;
                if (attr.value().size() > limit) return fail("An artwork element exceeds the opening resource limit.");
            }
        } else if (xml.isEndElement()) { --depth; if(!ancestry.isEmpty())ancestry.removeLast(); }
    }
    return !xml.hasError() || fail(xml.errorString());
}

namespace { thread_local ImportBudget *conversion = nullptr; }
void ImportTiming::mark(const char *phase) {
    static const QByteArray path = qgetenv("OMAVECTOR_IMPORT_TIMING");
    if (path.isEmpty()) return;
    static thread_local QElapsedTimer timer; static thread_local bool started = false;
    static thread_local std::clock_t cpuStart;
    if (!started) { timer.start(); cpuStart = std::clock(); started = true; }
    // The import runs in a worker whose stderr its parent keeps, so the
    // marks go to the named file (appended), one line each.
    if (FILE *out = fopen(path.constData(), "a")) {
        fprintf(out, "import-timing: %s %lld ms (pid %lld) cpu %.1f ms\n", phase, static_cast<long long>(timer.elapsed()), static_cast<long long>(QCoreApplication::applicationPid()),
                double(std::clock() - cpuStart) * 1000 / CLOCKS_PER_SEC);
        fclose(out);
    }
}
ImportBudget::ImportBudget() : previous(conversion) { if (!conversion) { conversion = this; timer.start(); lastTick = -1; } }
ImportBudget::ImportBudget(Trial trial) : previous(conversion) {
    if (previous) {
        std::copy(std::begin(previous->used), std::end(previous->used), used);
        // A completed fallback needs no further conversion. Let verification
        // use the existing allowance, retaining time to unwind and return it.
        const qint64 reserve = trial.reserve >= 0 ? trial.reserve : trial.fallbackReady ? 1000 : 20000;
        limit = std::max<qint64>(0, previous->limit - previous->timer.elapsed() - reserve);
    }
    // The reading that encloses the conversion can have the earlier deadline
    // (the import worker allows 55 s, then streams the result through its
    // checks). A trial that ran to the conversion's limit would leave the
    // finished fallback no time there, and the whole import would fail.
    if (active) {
        const qint64 afterwards = trial.reserve >= 0 ? trial.reserve : trial.fallbackReady ? 5000 : 20000;
        limit = std::min<qint64>(previous ? limit : std::numeric_limits<qint64>::max(),
                                 std::max<qint64>(0, active->timeout - active->timer.elapsed() - afterwards));
    }
    conversion = this; timer.start(); lastTick = -1;
}
ImportBudget::~ImportBudget() { if (conversion == this) conversion = previous; }
qint64 ImportBudget::remaining() {
    return conversion ? conversion->limit - conversion->timer.elapsed() : std::numeric_limits<qint64>::max();
}
void ImportBudget::checkpoint() {
    ReadBudget::checkpoint();
}
void ImportBudget::conversionCheckpoint(bool timed) {
    if (!conversion) return;
    if (timed && conversion->timer.elapsed() > conversion->limit)
        conversion->failure = conversion->previous ? "Native import trial exceeded its allotted time." : "Artwork conversion exceeded 4 minutes.";
    if (!conversion->failure.isEmpty()) throw std::runtime_error(conversion->failure.toStdString());
}
void ImportBudget::charge(Resource resource, qint64 amount) {
    checkpoint();
    if (!conversion) return;
    // Operations count every content token (operands too, and a census pass
    // before the drawing one). Time bounds the work; this bound only stops a
    // runaway loop early, so a dense converted EPS (tens of millions of
    // tokens) must still fit.
    static constexpr qint64 limits[] = {16384LL*1024*1024, 2048LL*1024*1024, 1024LL*1024*1024, 200000, 60000000};
    static const char *names[] = {"decoded data", "decoded image storage", "expanded SVG", "expanded objects", "drawing operations"};
    if (amount < 0 || amount > limits[resource] - conversion->used[resource]) {
        conversion->failure = QStringLiteral("Artwork exceeds the cumulative %1 limit. The document was not opened.").arg(QLatin1String(names[resource]));
        checkpoint();
    }
    conversion->used[resource] += amount;
}

ImportBudget::Reservation::Reservation(Resource r, qint64 count) : budget(conversion), resource(r), amount(count) {
    charge(resource, amount);
}
ImportBudget::Reservation::~Reservation() { if (budget) budget->used[resource] -= amount; }
