#pragma once

#include <istream>
#include <string>

namespace Tunings
{
/** Reads a line that ends with LF, CR or CR LF, the last one with nothing. The stream only fails if there was no line. */
inline std::istream& getlineEndingIndependent (std::istream& stream, std::string& line)
{
    line.clear();
    char character;

    while (stream.get (character))
    {
        if (character == '\r' && stream.peek() == '\n')
            stream.get (character);

        if (character == '\n' || character == '\r')
            return stream;

        line += character;
    }

    stream.clear (line.empty() ? std::ios::eofbit | std::ios::failbit : std::ios::eofbit);
    return stream;
}
} // namespace Tunings
