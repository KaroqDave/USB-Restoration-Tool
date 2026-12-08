#pragma once

#include <QString>

namespace usbrestore {

// The only folder the app writes into: the one it was launched from. For an AppImage that is the
// folder holding the .AppImage file, not the read-only mount it runs from.
QString appFolder();

// Whether settings and the log may be written there. As root it only accepts a folder a user owns
// and others cannot write to: not /usr/bin, and not /tmp, where a planted link could redirect it.
bool canWriteInAppFolder();

// A file root just created in someone else's folder goes to that folder's owner, who can then
// delete it without sudo.
void giveToAppFolderOwner(const QString &path);

// Tests point the app at a temporary folder instead of the build directory.
void setAppFolderForTesting(const QString &folder);

} // namespace usbrestore
