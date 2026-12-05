#pragma once

#include <string>

// Saved reading percentage, or -1 when unavailable. Never builds reading caches.
// YACP Home includes the displayed EPUB page, as its reader does. Other
// callers retain CrossPoint's percentage of pages preceding that page.
class Epub;
class Xtc;

int loadBookProgress(const Epub& epub, bool includeDisplayedPage, int* spineIndex = nullptr);
int loadBookProgress(const Xtc& xtc);
int loadBookProgress(const std::string& path, bool includeDisplayedPage = false);
