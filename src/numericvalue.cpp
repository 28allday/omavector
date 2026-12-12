#include "numericvalue.h"
#include <QCoreApplication>
#include <QtQml/qqml.h>
#include <cmath>

void NumericValue::setValue(qreal value) {
    if (!std::isfinite(value) || value == m_value) return;
    m_value = value;
    emit valueChanged();
}

namespace {
void registerNumericValue() {
    qmlRegisterType<NumericValue>("OmaVector.Controls", 1, 0, "NumericValue");
}
}
Q_COREAPP_STARTUP_FUNCTION(registerNumericValue)
