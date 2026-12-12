#pragma once
#include "core/lang/tokens.h"
#include <vector>
namespace libnoisemaker {
// The tokens of a caller's token list. Throws P001 when it is not a list of
// tokens.
std::vector<Token> tokensFromValue(const Value& tokens);
Value parse(const std::vector<Token>& tokens);
Value parse(const std::vector<Token>& tokens, const Value& options);
}
