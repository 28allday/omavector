#pragma once
#include <QObject>

// A control may change its current value without discarding the binding that
// supplies later backend updates. Calling this setter from QML retains that
// binding; assigning to a QML property from JavaScript would remove it.
class NumericValue : public QObject {
    Q_OBJECT
    Q_PROPERTY(qreal value READ value WRITE setValue NOTIFY valueChanged)
public:
    explicit NumericValue(QObject *parent = nullptr) : QObject(parent) {}
    qreal value() const { return m_value; }
    Q_INVOKABLE void setValue(qreal value);
signals:
    void valueChanged();
private:
    qreal m_value = 0;
};
