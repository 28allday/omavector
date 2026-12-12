// Bounded, non-executing codec for Illustrator's ATE data dictionaries.
// Untouched input roundtrips byte-for-byte, including unknown fields/trivia.
// This validates data syntax, not Adobe text-model or glyph-cache semantics.
#pragma once
#include <QByteArray>
#include <QString>
#include <QVector>
#include <optional>

namespace AteCodec {
struct Limits {
    qsizetype bytes = 32 * 1024 * 1024;
    qsizetype nodes = 1000000;
    int depth = 96;
};

class Parser;
struct Encoder;
class Node {
public:
    enum class Kind { Dictionary, Array, Name, String, Integer, Real, Boolean, Null };
    // Structural edits can invalidate child pointers, as with QVector.
    Kind kind() const { return m_kind; }
    qsizetype size() const;
    const Node *get(const QByteArray &key) const;
    Node *get(const QByteArray &key);
    const Node *at(qsizetype index) const;
    Node *at(qsizetype index);
    // Dictionary entries remain in source order. Values are separate from
    // keys, so modifying a value cannot accidentally produce a duplicate key.
    QByteArray key(qsizetype index) const;
    const Node *value(qsizetype index) const;
    Node *value(qsizetype index);
    QByteArray bytes() const; // String/Name bytes; no UTF-16 normalization.
    QByteArray numberSpelling() const;
    qint64 toInteger(bool *ok = nullptr) const;
    double toReal(bool *ok = nullptr) const;
    bool toBoolean(bool *ok = nullptr) const;

    static Node dictionary(bool implicit = false);
    static Node array();
    static Node string(QByteArray bytes);
    static Node integer(qint64 value);
    static std::optional<Node> real(double value);
    static std::optional<Node> name(QByteArray bytes);
    static Node boolean(bool value);
    static Node null();
    bool set(const QByteArray &key, Node value, QString *error = nullptr);
    bool append(Node value, QString *error = nullptr); // Arrays only.
    bool replace(qsizetype index, Node value, QString *error = nullptr);

private:
    friend class Parser;
    friend struct Encoder;
    Kind m_kind = Kind::Null;
    QByteArray m_value;
    QByteArray m_spelling;
    QVector<Node> m_children;
    QVector<QByteArray> m_gaps;
    QByteArray m_closing;
    void appendChild(Node value);
};

class Document {
public:
    Document() : m_root(Node::dictionary(true)) {}
    Node &root() { return m_root; }
    const Node &root() const { return m_root; }
private:
    friend class Parser;
    friend bool serialize(const Document &, QByteArray *, QString *, const Limits &);
    Node m_root;
    QByteArray m_before, m_after;
};

// Limits may be lowered by callers, never raised beyond the defaults.
// Output parameters are only replaced on success; failures include a reason.
bool parse(const QByteArray &bytes, Document *out, QString *error = nullptr, const Limits &limits = {});
bool serialize(const Document &document, QByteArray *out, QString *error = nullptr, const Limits &limits = {});
} // namespace AteCodec
