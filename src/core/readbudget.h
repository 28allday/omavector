#pragma once
#include <atomic>
#include <stdexcept>
#include <QByteArray>
#include <QString>
#include <QElapsedTimer>

// Scoped to one reader thread. Normal scripts keep their API.
// The isolated worker validates before the UI-side preparation sees a result.
class ReadBudget {
public:
    // A compositor can retry an undrawn region in smaller tiles. Deadlines,
    // cancellation and malformed artwork remain ordinary terminal errors.
    class MemoryLimit : public std::runtime_error {
    public:
        using std::runtime_error::runtime_error;
    };
    // Includes clipping-definition wrappers as well as selectable artwork.
    // Converted EPS can contain many small, individually clipped image tiles.
    static constexpr int ElementLimit = 300000;
    explicit ReadBudget(const std::atomic_bool *cancel = nullptr, int milliseconds = 30000);
    ~ReadBudget();
    static void checkpoint();
    enum class XmlPart { Other, Gradient, Row, Patch, Stop, ColourGradient };
    static XmlPart xmlPart(QStringView name, QStringView ns, XmlPart parent);
    class NodeScope {
    public:
        explicit NodeScope(XmlPart part = XmlPart::Other); ~NodeScope();
        NodeScope(const NodeScope &) = delete;
        NodeScope &operator=(const NodeScope &) = delete;
    private:
        ReadBudget *budget;
    };
    class Memory {
    public:
        // `what` names the buffer in the limit's message (an image, a layer).
        explicit Memory(qint64 bytes, const char *what = nullptr); ~Memory();
        Memory(const Memory &) = delete;
        Memory &operator=(const Memory &) = delete;
    private:
        ReadBudget *budget; qint64 bytes;
    };
    static bool validate(const QByteArray &, QString *error);
private:
    friend class ImportBudget;   // a trial also respects the enclosing read deadline
    ReadBudget *previous;
    const std::atomic_bool *cancelled;
    QElapsedTimer timer;
    int timeout;
    int depth = 0, nodes = 0, paintNodes = 0;
    qint64 temporaryBytes = 0;
};

// Conversion work and peak live raster storage, shared across nested readers.
// Limits are charged before allocation; failures remain sticky even if a
// third-party decoder catches an exception and tries another decoding path.
// OMAVECTOR_IMPORT_TIMING=<file> appends the elapsed time at each phase of
// an import to that file ("import-timing: <phase> <ms>"), for finding where
// a slow file spends its opening time.
namespace ImportTiming { void mark(const char *phase); }


class ImportBudget {
public:
    enum Resource { Decoded, Raster, Output, Objects, Operations, Resources };
    // An image beyond this many pixels is read at every step-th sample
    // rather than refused: 12 megapixels keep its retained components (16
    // bytes a pixel) inside the 256 MiB rendering bound with room to spare.
    static constexpr qint64 ReducedImagePixels = 12LL*1024*1024;
    ImportBudget(); ~ImportBudget();
    // A trial inside the active budget starts from its usage and remaining
    // time less a reserve; a trial failure never becomes the outer budget's
    // failure. Pending fallback conversion keeps 20 s. When the complete
    // fallback is already in memory, only a 1 s handoff reserve is needed.
    // `reserve` (milliseconds, when set) replaces both defaults: the time the
    // enclosing work keeps after this trial, whichever deadline is nearer.
    struct Trial { bool fallbackReady = false; qint64 reserve = -1; };
    explicit ImportBudget(Trial);
    class Reservation {
    public:
        Reservation(Resource resource, qint64 amount); ~Reservation();
        Reservation(const Reservation &) = delete;
        Reservation &operator=(const Reservation &) = delete;
    private:
        ImportBudget *budget; Resource resource; qint64 amount;
    };
    static void charge(Resource resource, qint64 amount);
    static void checkpoint();
    // Milliseconds left before the innermost conversion or trial must stop;
    // effectively unlimited outside one.
    static qint64 remaining();
private:
    friend class ReadBudget;
    static void conversionCheckpoint(bool timed = true);
    ImportBudget *previous;
    qint64 used[Resources]{};
    QString failure;
    QElapsedTimer timer;
    qint64 limit = 240000;
};
