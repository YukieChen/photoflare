#ifndef PROJECTFILE_H
#define PROJECTFILE_H

#include "Document.h"
#include <QString>

// .pfl project file: a QDataStream container holding the canvas size and,
// per layer, name/visibility/opacity/blend mode plus the pixels as PNG.
// No external dependency; PNG already compresses, so no zip layer needed.
namespace ProjectFile {
bool save(const Document &document, const QString &fileName, QString *error = nullptr);
bool load(const QString &fileName, Document *document, QString *error = nullptr);
bool isProjectFile(const QString &fileName);
}

#endif // PROJECTFILE_H
