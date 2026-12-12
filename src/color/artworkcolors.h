#pragma once
#include <QString>
class Document;
// Convert a private imported document before its nodes enter the destination.
// Returns a diagnostic when editable, appearance-preserving conversion cannot
// be guaranteed; the destination document and its undo history are untouched.
QString convertImportedColors(Document &source, const Document &destination);
