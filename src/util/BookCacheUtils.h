#pragma once

#include <string>

// Clears the reading cache for a book file if its extension is recognized
// (EPUB, XTC, or TXT). Does nothing for other file types.
void clearBookCache(const std::string& path);

// Call after the file at `path` is replaced, renamed into place or removed. If it
// is a custom sleep image (/sleep.bmp, /sleep_<id>.bmp, or a file in /sleep or
// /.sleep; a directory path ending in '/' also matches), removes the converted
// copies (/.crosspoint/sleep_*.bmp) so the next sleep converts it again.
void sleepImageChanged(const char* path);

// Returns true if the directory name matches a book cache entry.
bool isBookCacheDirectoryName(const char* name);
