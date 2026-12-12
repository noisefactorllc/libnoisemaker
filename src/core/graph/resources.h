#pragma once

#include "core/lang/enums.h"

namespace libnoisemaker {

struct PassIO {
    JsVector<JsText> inputs;
    JsVector<JsText> outputs;
    JsText nodeId{};
    JsText stateId{};  // the prefix of the node's own textures, when it is not nodeId
};

struct TexLifetime {
    int start = 0;
    int end = 0;
};

JsMap<JsText, TexLifetime> analyzeLiveness(const JsVector<PassIO>& passes);
JsObject allocateResources(const JsVector<PassIO>& passes);

}  // namespace libnoisemaker
