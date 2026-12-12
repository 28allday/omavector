#pragma once
#include <QByteArray>
#include <QPainterPath>
#include <QString>
#include <QMap>
class QRawFont;
#include <memory>

// Embedded PDF font programs are read for character recovery and vector
// outlines. They are not installed into the user's font database.
class PdfFontProgram {
  public:
    explicit PdfFontProgram(const QByteArray &);
    ~PdfFontProgram();
    bool valid() const;
    QString familyName() const;
    QByteArray postScriptName() const;
    // Recover the exact selected installed face as a standalone program.
    // Collection faces are selected explicitly and all identity/shape tables
    // are checked against Qt before retaining the original OpenType tables.
    static QByteArray installedSource(const QRawFont &);
    bool compatibleFullFont(const QByteArray &) const;
    int glyphForCid(int cid) const;
    QString unicode(int glyph) const;
    QString glyphName(int glyph) const;
    int glyphForSimple(int code, const QString &name, const QString &text, bool symbolic, bool builtin) const;
    QPainterPath outline(int glyph, bool includeNotdef = false) const; // em units, PDF y-up coordinates
    // A portable SFNT with a private family identity. Original outlines,
    // advances and PostScript identity are retained. Raw CFF fonts acquire
    // the standard OpenType tables needed by layout and PDF writers.
    QByteArray isolatedOpenType(const QString &family, const QMap<quint32,quint32> &unicode = {}) const;
    // Supplement a subset with measurements retained in its source layout.
    // Pair keys are (left glyph << 16) | right glyph; values are em units.
    // Existing positioning tables are never replaced. OVAM retains the
    // design ascender separately from the font's global vertical extent.
    QByteArray withLayoutMetrics(const QMap<quint32,qreal> &pairs, qreal ascender = 0) const;
    static qreal recoveredAscender(const QRawFont &); // em units; zero if absent
  private:
    struct Data;
    std::unique_ptr<Data> d;
};
