// Written anew from a specification for this port.
#pragma once

#include <cstddef>
#include <string_view>

namespace surge_utf8
{

// True if the text consists only of the byte sequences in the table "Well-Formed UTF-8 Byte Sequences" of the Unicode Standard,
// chapter 3 (the same as RFC 3629, section 4).
inline bool isWellFormed (std::string_view text) noexcept
{
    const auto byteAt = [text] (std::size_t i) { return static_cast<unsigned char> (text[i]); };
    const auto isWithin = [] (unsigned char byte, unsigned char low, unsigned char high) { return byte >= low && byte <= high; };

    std::size_t position = 0;
    while (position < text.size())
    {
        const unsigned char lead = byteAt (position);
        std::size_t length = 0;

        if (lead <= 0x7F)
            length = 1;
        else if (isWithin (lead, 0xC2, 0xDF)) // C0 and C1 could only begin overlong forms
            length = 2;
        else if (isWithin (lead, 0xE0, 0xEF))
            length = 3;
        else if (isWithin (lead, 0xF0, 0xF4)) // from F5 on the number would be above U+10FFFF
            length = 4;
        else
            return false;

        if (length > text.size() - position)
            return false;

        if (length > 1)
        {
            // After four of the leads the second byte has a narrower range than the other continuation bytes.
            const unsigned char low = lead == 0xE0 ? 0xA0   // below: overlong
                                    : lead == 0xF0 ? 0x90   // below: overlong
                                                   : 0x80;
            const unsigned char high = lead == 0xED ? 0x9F  // above: surrogates
                                     : lead == 0xF4 ? 0x8F  // above: beyond U+10FFFF
                                                    : 0xBF;
            if (! isWithin (byteAt (position + 1), low, high))
                return false;
        }

        for (std::size_t i = 2; i < length; ++i)
            if (! isWithin (byteAt (position + i), 0x80, 0xBF))
                return false;

        position += length;
    }
    return true;
}

} // namespace surge_utf8
