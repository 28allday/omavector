#pragma once
#include <QVariantMap>
#include <memory>
#include "core/pathdata.h"
class Backend;
class Document;
class Node;
namespace NativeOperations {
QVariantMap run(Backend &backend, const QVariantMap &request);
QVariantList encodePath(const PathData &path);
bool decodePath(const QVariantList &data, PathData *path, int *budget);
std::unique_ptr<Node> decodeNode(const QVariantMap &data, Document *source, QString *error, int *budget, int depth = 0);
}
