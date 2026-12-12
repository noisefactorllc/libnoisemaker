#pragma once

#include "core/value/value.h"

namespace libnoisemaker {

// The grammar in runtime/shaders-pragma.js applies to both source and compiled graphs.
inline bool isLegacy1xShadersVersion(const JsString& version) {
    if (version.empty()) return false;
    int partIndex = 0;
    int partStart = 0;
    const int n = static_cast<int>(version.size());
    for (int i = 0; i <= n; ++i) {
        if (i < n && version.at(i) != u'.') continue;
        const int len = i - partStart;
        if (len <= 0 || partIndex >= 3) return false;
        for (int j = partStart; j < i; ++j) {
            const char16_t c = version.at(j);
            if (c < u'0' || c > u'9') return false;
        }
        if (partIndex == 0) {
            if (len != 1 || version.at(partStart) != u'1') return false;
        } else if (len > 1 && version.at(partStart) == u'0') {
            return false;
        }
        ++partIndex;
        partStart = i + 1;
    }
    return partIndex >= 1 && partIndex <= 3;
}

}  // namespace libnoisemaker
