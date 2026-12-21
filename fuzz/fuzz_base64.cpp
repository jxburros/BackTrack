// libFuzzer harness: base64, as audio_base64 arrives in /transcribe and
// /separate. Input: the text of the field.
//
// Checks beyond "no crash": what decodes re-encodes to text that decodes to
// the same bytes, and any bytes survive encode then decode.

#include "backtrack/base64.h"

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t * data, size_t size) {
    const std::string text(reinterpret_cast<const char *>(data), size);
    try {
        const std::vector<uint8_t> bytes = backtrack::base64_decode(text);
        if (backtrack::base64_decode(backtrack::base64_encode(bytes)) != bytes) std::abort();
    } catch (const std::exception &) {
    }
    const std::vector<uint8_t> raw(data, data + size);
    if (backtrack::base64_decode(backtrack::base64_encode(raw)) != raw) std::abort();
    return 0;
}
