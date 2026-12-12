#pragma once
#include <QByteArrayView>
#include <QCryptographicHash>
#include <initializer_list>

// Image identities need the same SHA-256 bytes on every renderer thread.
// Reuse only the digest context, avoiding repeated crypto-provider discovery;
// neither caller input nor mutable incremental state escapes this function.
namespace RenderHash {
inline QByteArray sha256(std::initializer_list<QByteArrayView> parts) {
    thread_local QCryptographicHash digest(QCryptographicHash::Sha256);
    digest.reset();
    for (const auto part : parts) digest.addData(part);
    return digest.result();
}
inline QByteArray sha256(QByteArrayView bytes) { return sha256({bytes}); }
}
