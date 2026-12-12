#pragma once
#include <QString>
#include <QVariantList>
#include <QVariantMap>
class Document;
namespace DocumentFonts {
QVariantList families(const Document &, bool diagnostics, const QString &symbol = {}, const QString &pattern = {}, const QString &clip = {});
QVariantMap diagnostics(const Document &, const QString &family = {}, const QString &symbol = {}, const QString &pattern = {}, const QString &clip = {});
}
