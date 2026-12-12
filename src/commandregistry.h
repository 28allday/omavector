#pragma once
#include <QVariantList>
#include <QStringList>
class Backend;

// One typed dispatch/catalogue shared by scripts and recorded UI actions.
// Call only on the backend's thread; no QObject pointers cross the bridge.
namespace CommandRegistry {
QVariantList entries(const Backend *backend);
QVariantMap invoke(Backend *backend, const QString &kind, const QString &name, const QVariantList &args);
QVariant plainValue(const QVariant &value);
bool recordable(const QString &name);
QStringList descriptions(const Backend *backend);
}
