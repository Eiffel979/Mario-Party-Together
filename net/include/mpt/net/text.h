#pragma once

// Text that other players wrote and this one will see (ADR 0015 §5.4): room names and the like. One
// rule for the room-listing service, which refuses to store such text, and the app, which does not
// trust the service.

#include <string>
#include <string_view>

namespace mpt::net {

// `utf8` must be valid UTF-8.
std::u32string decodeUtf8(std::string_view utf8);

// Control, bidirectional, zero-width, tag, private-use and unassigned characters, variation
// selectors and others that show nothing or change how the text around them is shown.
bool isRefusedCodePoint(char32_t c);

}  // namespace mpt::net
