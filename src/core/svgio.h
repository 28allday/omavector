// SVG reader/writer for Document. The reader keeps every attribute,
// element and namespace it does not understand; the writer emits them
// back, so a file survives an open/save round trip with its foreign
// content intact.
#pragma once
#include <QByteArray>
#include <QString>
#include <QTransform>
#include <QRegularExpression>

class Document;
struct NodeProps;
class Node;
struct MeshGradient;
struct TextData;

namespace SvgIo {
bool read(Document &doc, const QByteArray &data, QString *error);
QString write(const Document &doc, const QString &outputPath = {});
// Fragments (clipboard): a list of nodes as an <svg> snippet and back.
QString writeFragment(const QList<const Node *> &nodes, const Document *doc = nullptr);
// Exact editable story metadata shared by the SVG writer and native import.
QString textStoryData(const TextData &text);

QTransform parseTransform(const QString &s, bool *ok = nullptr);
// The separator between numbers in an attribute list ("[\\s,]+"), compiled once.
const QRegularExpression &numberSeparators();
QString transformToSvg(const QTransform &t, int precision = 4);
qreal parseLength(const QString &s, bool *ok = nullptr);
QString escapeXml(const QString &s, bool attribute = false);
QString meshDefinition(const QString &id, const MeshGradient &mesh, const QTransform &matrix = {});
}
