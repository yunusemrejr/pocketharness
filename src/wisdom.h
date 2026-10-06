// PocketHarness - the wisdom book: a compact doctrine that is always in the
// frozen system prompt, plus domain sections retrieved per request (BM25)
// for the planning brief. ~/.config/pocketharness/wisdom.md ("## " sections)
// replaces the built-in book when present.
#pragma once

#include <string>
#include "common.h"

namespace pocket {

const std::string& wisdomDoctrine();
// The most relevant book sections for a request, within maxBytes.
std::string wisdomFor(const std::string& request, size_t maxBytes);
// Select up to three whole Markdown sections from project-owned notes. No
// provider, vector DB, writes or frozen-prefix changes; sources remain explicit.
Result<std::string> projectMemory(const std::string& workspace, const std::string& query,
                                  size_t maxBytes = 1800, size_t minTerms = 2);

}  // namespace pocket
