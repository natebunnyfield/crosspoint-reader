#pragma once

#include <cstddef>
#include <string>
#include <vector>

// The CJK break rules body-text line breaking uses, shared with TextBlock so a ruby annotation
// splits into the same "characters" for ruby-align: space-around (upstream 9c3fbdd15). Defined
// in ParsedText.cpp beside the rules themselves; upstream moved them into a CjkBreaks.cpp, which
// the fork does not, to add no translation unit.
namespace CjkBreaks {

// Byte offsets inside `text` where it splits into tokens. Empty => the text is a single token.
// Combining marks and no-break punctuation stay attached to their neighbor.
std::vector<size_t> characterBreakByteOffsets(const std::string& text);

}  // namespace CjkBreaks
