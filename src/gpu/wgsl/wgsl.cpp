#include "gpu/wgsl/wgsl.h"

#include "core/catalog/catalog.h"
#include "core/edit/jsv.h"
#include "core/value/js_number.h"
#include "core/value/parse_double.h"
#include "gpu/wgsl/jsre.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <system_error>
#include <map>
#include <memory>
#include <set>
#include <string>

namespace libnoisemaker::wgsl {

namespace {

using jsre::Match;
using jsre::Regex;

bool is_js_space(char16_t c) {
    switch (c) {
        case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x20: case 0xA0: case 0x1680:
        case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000: case 0xFEFF:
            return true;
        default:
            return c >= 0x2000 && c <= 0x200A;
    }
}

// String.prototype.trim
JsString trim(const JsString& s) {
    size_t start = 0, end = s.size();
    while (start < end && is_js_space(s[start])) ++start;
    while (end > start && is_js_space(s[end - 1])) --end;
    return s.substr(start, end - start);
}

// String.prototype.toLowerCase for the ASCII text these call sites compare.
JsString lower(JsString s) {
    for (char16_t& c : s) {
        if (c >= u'A' && c <= u'Z') c = char16_t(c + 32);
    }
    return s;
}

bool contains(const JsString& s, const char16_t* needle) { return s.find(needle) != JsString::npos; }

// parseInt(digits, 10) for a run of \d: Infinity past the largest double.
double parse_digits(const JsString& digits) {
    const std::string text = js_to_utf8(digits);
    double value = 0;
    const auto result = parse_double(text.data(), text.data() + text.size(), value);
    if (result.ec == std::errc::result_out_of_range) return std::numeric_limits<double>::infinity();
    return value;
}

double js_ceil_div_mul(double offset, double align) { return std::ceil(offset / align) * align; }

const std::vector<char16_t> kComponentOrder = {u'x', u'y', u'z', u'w'};

double component_order(const JsString& components) {
    const auto it = std::find(kComponentOrder.begin(), kComponentOrder.end(), components.empty() ? 0 : components[0]);
    return it == kComponentOrder.end() ? std::nan("") : double(it - kComponentOrder.begin());
}

// layout.sort((a, b) => a.slot - b.slot || componentOrder[...] - componentOrder[...]),
// a stable sort as V8's is.
void sort_slots(std::vector<SlotField>& layout) {
    std::stable_sort(layout.begin(), layout.end(), [](const SlotField& a, const SlotField& b) {
        if (a.slot != b.slot) return a.slot < b.slot;
        return component_order(a.components) < component_order(b.components);
    });
}

struct TypeSize {
    double size;
    double align;
};

std::optional<JsString> extractStructBody(const JsString& clean, const JsString& name);
TypeSize computeWgslStructLayout(const JsString& body, const JsString& source, std::set<JsString>& visiting);

TypeSize computeWgslTypeSize(const JsString& typeExpr, const JsString& source, std::set<JsString>& visiting) {
    static const Regex arrayRe(u"^array\\s*<\\s*(.+?)\\s*,\\s*(\\d+)\\s*>$");
    if (auto m = arrayRe.exec(typeExpr)) {
        const TypeSize elem = computeWgslTypeSize(m->str(typeExpr, 1), source, visiting);
        const double count = parse_digits(m->str(typeExpr, 2));
        const double stride = elem.size > 0 ? js_ceil_div_mul(elem.size, 16) : 16;
        return {stride * count, std::max(elem.align, 16.0)};
    }
    static const Regex spaces(u"\\s+", u"g");
    const JsString t = jsre::replace_all(spaces, typeExpr, u"");
    static const std::map<JsString, TypeSize> sizes = {
        {u"f32", {4, 4}}, {u"i32", {4, 4}}, {u"u32", {4, 4}}, {u"f16", {2, 2}}, {u"bool", {4, 4}},
        {u"vec2<f32>", {8, 8}}, {u"vec2f", {8, 8}}, {u"vec2<i32>", {8, 8}}, {u"vec2i", {8, 8}},
        {u"vec2<u32>", {8, 8}}, {u"vec2u", {8, 8}},
        {u"vec3<f32>", {12, 16}}, {u"vec3f", {12, 16}}, {u"vec3<i32>", {12, 16}}, {u"vec3i", {12, 16}},
        {u"vec3<u32>", {12, 16}}, {u"vec3u", {12, 16}},
        {u"vec4<f32>", {16, 16}}, {u"vec4f", {16, 16}}, {u"vec4<i32>", {16, 16}}, {u"vec4i", {16, 16}},
        {u"vec4<u32>", {16, 16}}, {u"vec4u", {16, 16}},
        {u"mat3x3<f32>", {48, 16}}, {u"mat3x3f", {48, 16}}, {u"mat4x4<f32>", {64, 16}}, {u"mat4x4f", {64, 16}},
    };
    const auto it = sizes.find(t);
    if (it != sizes.end()) return it->second;
    static const Regex identifier(u"^[A-Za-z_]\\w*$");
    if (identifier.test(t) && !visiting.contains(t)) {
        if (const auto body = extractStructBody(source, t)) {
            visiting.insert(t);
            const auto nested = computeWgslStructLayout(*body, source, visiting);
            visiting.erase(t);
            if (nested.size > 0) return {js_ceil_div_mul(nested.size, 16), std::max(nested.align, 16.0)};
        }
    }
    return {0, 4};
}

TypeSize computeWgslStructLayout(const JsString& cleaned, const JsString& source, std::set<JsString>& visiting) {
    std::vector<JsString> fields;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < cleaned.size(); ++i) {
        const char16_t c = cleaned[i];
        if (c == u'<') ++depth;
        else if (c == u'>') --depth;
        else if ((c == u',' || c == u';') && depth == 0) {
            const JsString piece = trim(cleaned.substr(start, i - start));
            if (!piece.empty()) fields.push_back(piece);
            start = i + 1;
        }
    }
    const JsString tail = trim(cleaned.substr(start));
    if (!tail.empty()) fields.push_back(tail);

    double offset = 0;
    double maxAlign = 4;
    for (const JsString& field : fields) {
        const size_t colon = field.find(u':');
        if (colon == JsString::npos) continue;
        const TypeSize ts = computeWgslTypeSize(trim(field.substr(colon + 1)), source, visiting);
        if (ts.size == 0) continue;
        offset = js_ceil_div_mul(offset, ts.align);
        offset += ts.size;
        if (ts.align > maxAlign) maxAlign = ts.align;
    }
    return {js_ceil_div_mul(offset, maxAlign), maxAlign};
}

struct TypeInfo {
    double size;
    double align;
    const char16_t* baseType;
    double components;
};

TypeInfo getWgslTypeInfo(const JsString& type) {
    static const std::map<JsString, TypeInfo> types = {
        {u"f32", {4, 4, u"float", 1}}, {u"i32", {4, 4, u"int", 1}}, {u"u32", {4, 4, u"uint", 1}},
        {u"vec2f", {8, 8, u"float", 2}}, {u"vec2<f32>", {8, 8, u"float", 2}},
        {u"vec3f", {12, 16, u"float", 3}}, {u"vec3<f32>", {12, 16, u"float", 3}},
        {u"vec4f", {16, 16, u"float", 4}}, {u"vec4<f32>", {16, 16, u"float", 4}},
        {u"vec2i", {8, 8, u"int", 2}}, {u"vec2<i32>", {8, 8, u"int", 2}},
        {u"vec3i", {12, 16, u"int", 3}}, {u"vec3<i32>", {12, 16, u"int", 3}},
        {u"vec4i", {16, 16, u"int", 4}}, {u"vec4<i32>", {16, 16, u"int", 4}},
        {u"vec2u", {8, 8, u"uint", 2}}, {u"vec2<u32>", {8, 8, u"uint", 2}},
        {u"vec3u", {12, 16, u"uint", 3}}, {u"vec3<u32>", {12, 16, u"uint", 3}},
        {u"vec4u", {16, 16, u"uint", 4}}, {u"vec4<u32>", {16, 16, u"uint", 4}},
        {u"mat4x4f", {64, 16, u"float", 16}}, {u"mat4x4<f32>", {64, 16, u"float", 16}},
    };
    const auto it = types.find(lower(type));
    return it == types.end() ? TypeInfo{4, 4, u"float", 1} : it->second;
}

// parseWgslStructByteLayout; nullopt is the reference's null.
std::optional<std::pair<std::vector<ByteField>, double>> parseWgslStructByteLayout(const JsString& source) {
    const Regex structRe(u"struct\\s+(\\w*(?:Params|Uniforms|Config|Settings))\\s*\\{([^}]+)\\}", u"gi");
    const auto structMatch = structRe.exec(source);
    if (!structMatch) return std::nullopt;
    const JsString annotated = structMatch->str(source, 2);
    static const Regex namedComment(u"\\/\\/\\s*\\(\\s*\\w+(?:\\s*,\\s*\\w+)+\\s*\\)");
    if (namedComment.test(annotated)) return std::nullopt;
    const JsString structBody = stripComments(annotated);
    static const Regex arrayField(u"\\barray\\s*<");
    if (arrayField.test(structBody)) return std::nullopt;

    const JsString structName = structMatch->str(source, 1);
    const Regex bindingRe(u"var<uniform>\\s+(\\w+)\\s*:\\s*" + structName + u"\\s*;");
    const auto bindingMatch = bindingRe.exec(source);
    if (!bindingMatch) return std::nullopt;
    const JsString uniformVarName = bindingMatch->str(source, 1);

    const Regex fieldRe(u"(\\w+)\\s*:\\s*(f32|i32|u32|vec2f|vec3f|vec4f|vec2<f32>|vec3<f32>|vec4<f32>|vec2i|vec3i|vec4i|"
                        u"vec2<i32>|vec3<i32>|vec4<i32>|vec2u|vec3u|vec4u|vec2<u32>|vec3<u32>|vec4<u32>|mat4x4f|mat4x4<f32>)",
                        u"gi");
    std::vector<ByteField> layout;
    double offset = 0;
    double maxAlign = 4;
    for (const Match& m : jsre::match_all(fieldRe, structBody)) {
        const JsString fieldName = m.str(structBody, 1);
        const JsString fieldType = lower(m.str(structBody, 2));
        const TypeInfo info = getWgslTypeInfo(fieldType);
        maxAlign = std::max(maxAlign, info.align);
        offset = js_ceil_div_mul(offset, info.align);
        if (fieldName.starts_with(u"_") || lower(fieldName).starts_with(u"pad")) {
            offset += info.size;
            continue;
        }
        layout.push_back({fieldName, offset, info.size, info.baseType, info.components});
        offset += info.size;
    }
    const double structSize = js_ceil_div_mul(offset, maxAlign);
    const Regex usageRe(uniformVarName + u"\\.(\\w+)");
    if (!usageRe.test(source)) return std::nullopt;
    if (layout.empty()) return std::nullopt;
    return std::make_pair(std::move(layout), structSize);
}

std::vector<SlotField> parseNamedStructLayout(const JsString& source) {
    std::vector<SlotField> layout;
    static const char16_t* componentNames[] = {u"x", u"y", u"z", u"w"};
    const Regex structRe(u"struct\\s+(\\w*(?:Params|Uniforms|Config|Settings))\\s*\\{([^}]+)\\}", u"gi");
    for (const Match& structMatch : jsre::match_all(structRe, source)) {
        const JsString structBody = structMatch.str(source, 2);
        double slot = 0;
        const Regex fieldRe(u"(\\w+)\\s*:\\s*(vec[234]<f32>|f32|i32|u32|array<[^>]+>)[^,;\\n]*(?:,|;)?\\s*"
                            u"(?:\\/\\/\\s*\\(([^)]+)\\))?",
                            u"gi");
        for (const Match& m : jsre::match_all(fieldRe, structBody)) {
            const JsString fieldName = m.str(structBody, 1);
            const JsString fieldType = m.str(structBody, 2);
            double numComponents = 4;
            if (fieldType == u"f32" || fieldType == u"i32" || fieldType == u"u32") numComponents = 1;
            else if (fieldType.starts_with(u"vec2")) numComponents = 2;
            else if (fieldType.starts_with(u"vec3")) numComponents = 3;
            else if (fieldType.starts_with(u"vec4")) numComponents = 4;

            if (m.has(3) && !m.str(structBody, 3).empty()) {
                std::vector<JsString> names;
                const JsString comment = m.str(structBody, 3);
                size_t from = 0;
                while (true) {
                    const size_t comma = comment.find(u',', from);
                    names.push_back(trim(comment.substr(from, comma == JsString::npos ? JsString::npos : comma - from)));
                    if (comma == JsString::npos) break;
                    from = comma + 1;
                }
                for (size_t i = 0; i < std::min<size_t>(names.size(), size_t(numComponents)); ++i) {
                    const JsString& name = names[i];
                    if (!name.empty() && name != u"_" && !lower(name).starts_with(u"pad") &&
                        !lower(name).starts_with(u"unused") && !name.starts_with(u"_")) {
                        layout.push_back({name, slot, componentNames[i]});
                    }
                }
            } else if (numComponents == 1) {
                layout.push_back({fieldName, slot, u"x"});
            }
            ++slot;
        }
    }
    return layout;
}

std::vector<SlotField> parseParamsAccessLayout(const JsString& source) {
    std::vector<SlotField> layout;
    const Regex structRe(u"struct\\s+\\w*(?:Params|Uniforms|Config|Settings)\\s*\\{([^}]+)\\}", u"gi");
    const auto structMatch = structRe.exec(source);
    if (!structMatch) return layout;
    const JsString structBody = structMatch->str(source, 1);
    const Regex fieldOrderRe(u"(\\w+)\\s*:\\s*(?:vec[234]<f32>|f32|i32|u32|array<[^>]+>)", u"gi");
    std::map<JsString, double> fieldSlots;
    double slot = 0;
    for (const Match& m : jsre::match_all(fieldOrderRe, structBody)) fieldSlots[m.str(structBody, 1)] = slot++;

    const Regex accessRe(u"(?:let\\s+)?(\\w+)(?:\\s*:\\s*[^=\\n]+)?\\s*=\\s*(?:i32\\s*\\(\\s*)?params\\.(\\w+)\\.([xyzw]+)",
                         u"g");
    for (const Match& m : jsre::match_all(accessRe, source)) {
        const auto it = fieldSlots.find(m.str(source, 2));
        if (it != fieldSlots.end()) layout.push_back({m.str(source, 1), it->second, m.str(source, 3)});
    }
    sort_slots(layout);
    return layout;
}

// A Set of strings that keeps insertion order.
struct NameSet {
    std::vector<JsString> order;
    std::set<JsString> members;
    bool has(const JsString& name) const { return members.contains(name); }
    void add(const JsString& name) {
        if (members.insert(name).second) order.push_back(name);
    }
};

}  // namespace

JsString stripComments(const JsString& source) {
    JsString stripped;
    stripped.reserve(source.size());
    int blockDepth = 0;
    for (size_t i = 0; i < source.size();) {
        const char16_t c = source[i];
        const char16_t next = i + 1 < source.size() ? source[i + 1] : 0;
        if (blockDepth > 0) {
            if (c == u'/' && next == u'*') {
                stripped += u"  ";
                ++blockDepth;
                i += 2;
            } else if (c == u'*' && next == u'/') {
                stripped += u"  ";
                --blockDepth;
                i += 2;
            } else {
                stripped += c == u'\n' ? u'\n' : u' ';
                ++i;
            }
        } else if (c == u'/' && next == u'/') {
            stripped += u"  ";
            i += 2;
            while (i < source.size() && source[i] != u'\n') {
                stripped += u' ';
                ++i;
            }
        } else if (c == u'/' && next == u'*') {
            stripped += u"  ";
            blockDepth = 1;
            i += 2;
        } else {
            stripped += c;
            ++i;
        }
    }
    return stripped;
}

namespace {
struct Entry {
    JsString stage;
    JsString name;
    size_t afterName;
};

size_t skipSpace(const JsString& source, size_t pos) {
    while (pos < source.size() && is_js_space(source[pos])) ++pos;
    return pos;
}

size_t skipParens(const JsString& source, size_t pos) {
    if (pos >= source.size() || source[pos] != u'(') return JsString::npos;
    size_t depth = 1;
    while (++pos < source.size()) {
        if (source[pos] == u'(') ++depth;
        else if (source[pos] == u')' && --depth == 0) return pos + 1;
    }
    return JsString::npos;
}

std::vector<Entry> scanEntries(const JsString& clean) {
    static const Regex stage(u"@(vertex|fragment|compute)\\b", u"g");
    const auto word = [](char16_t c) {
        return (u'A' <= c && c <= u'Z') || (u'a' <= c && c <= u'z') || (u'0' <= c && c <= u'9') || c == u'_';
    };
    std::vector<Entry> entries;
    size_t next = 0;
    while (const auto match = stage.exec(clean, next)) {
        next = match->end();
        size_t pos = skipSpace(clean, next);
        while (pos < clean.size() && clean[pos] == u'@') {
            const size_t start = ++pos;
            while (pos < clean.size() && word(clean[pos])) ++pos;
            if (start == pos) {
                pos = JsString::npos;
                break;
            }
            pos = skipSpace(clean, pos);
            if (pos < clean.size() && clean[pos] == u'(') pos = skipSpace(clean, skipParens(clean, pos));
        }
        if (pos >= clean.size() || clean.compare(pos, 2, u"fn") != 0 ||
            pos + 2 >= clean.size() || !is_js_space(clean[pos + 2])) continue;
        const size_t start = skipSpace(clean, pos + 2);
        pos = start;
        while (pos < clean.size() && word(clean[pos])) ++pos;
        if (pos == start) continue;
        entries.push_back({match->str(clean, 1), clean.substr(start, pos - start), pos});
        next = pos;
    }
    return entries;
}
}  // namespace

EntryPoints detectEntryPoints(const JsString& source) {
    EntryPoints result;
    for (const auto& entry : scanEntries(stripComments(source))) {
        if (entry.stage == u"vertex" && !result.vertex) result.vertex = entry.name;
        if (entry.stage == u"fragment" && !result.fragment) result.fragment = entry.name;
        if (entry.stage == u"compute" && !result.compute) result.compute = entry.name;
    }
    return result;
}

std::vector<JsString> computeEntryPoints(const JsString& source) {
    std::vector<JsString> out;
    for (const auto& entry : scanEntries(stripComments(source))) {
        if (entry.stage == u"compute") out.push_back(entry.name);
    }
    return out;
}

std::vector<Binding> parseShaderBindings(const JsString& source) {
    const JsString clean = stripComments(source);
    static const Regex bindingRe(
        u"@group\\s*\\(\\s*(\\d+)\\s*\\)\\s*@binding\\s*\\(\\s*(\\d+)\\s*\\)\\s*var(?:<([^>]+)>)?\\s+(\\w+)\\s*:\\s*([^;]+)", u"g");
    std::vector<Binding> bindings;
    for (const Match& m : jsre::match_all(bindingRe, clean)) {
        Binding b;
        b.group = parse_digits(m.str(clean, 1));
        b.binding = parse_digits(m.str(clean, 2));
        b.storage = m.str(clean, 3);
        b.name = m.str(clean, 4);
        b.typeDecl = trim(m.str(clean, 5));
        if (contains(b.typeDecl, u"texture_storage_2d") || contains(b.typeDecl, u"texture_storage_3d"))
            b.type = u"storage_texture";
        else if (contains(b.typeDecl, u"texture_2d") || contains(b.typeDecl, u"texture_3d")) b.type = u"texture";
        else if (b.typeDecl == u"sampler") b.type = u"sampler";
        else if (contains(b.storage, u"uniform")) b.type = u"uniform";
        else if (contains(b.storage, u"storage")) b.type = u"storage";
        else b.type = u"unknown";
        bindings.push_back(std::move(b));
    }
    std::vector<Binding> filtered;
    for (const Binding& b : bindings) {
        if (b.type == u"storage_texture" || b.type == u"storage") {
            filtered.push_back(b);
            continue;
        }
        const Regex word(u"\\b" + b.name + u"\\b", u"g");
        if (jsre::match_all(word, clean).size() > 1) filtered.push_back(b);
    }
    std::stable_sort(filtered.begin(), filtered.end(), [](const Binding& a, const Binding& b) {
        if (a.group != b.group) return a.group < b.group;
        return a.binding < b.binding;
    });
    return filtered;
}

OrderedMap<JsString, std::vector<double>> parseEntryPointBindings(const JsString& input,
                                                                  const std::vector<Binding>& bindings) {
    const JsString source = stripComments(input);
    struct Function {
        JsString body;
        NameSet parameters;
    };
    OrderedMap<JsString, Function> functionBodies;
    auto findFunction = [&](const JsString& name) -> Function* {
        for (auto& [key, fn] : functionBodies) {
            if (key == name) return &fn;
        }
        return nullptr;
    };

    static const Regex functionRe(u"\\bfn\\s+(\\w+)\\s*\\(", u"g");
    static const Regex parameterRe(u"(?:^|,)\\s*(?:@\\w+\\s*\\([^)]*\\)\\s*)*([A-Za-z_]\\w*)\\s*:", u"g");
    size_t lastIndex = 0;
    while (auto functionMatch = functionRe.exec(source, lastIndex)) {
        lastIndex = functionMatch->end();
        const size_t parametersStart = lastIndex;
        const size_t parametersEnd = skipParens(source, parametersStart - 1);
        if (parametersEnd == JsString::npos) continue;
        NameSet parameters;
        const JsString parameterSource = source.substr(parametersStart, parametersEnd - 1 - parametersStart);
        for (const Match& p : jsre::match_all(parameterRe, parameterSource)) parameters.add(p.str(parameterSource, 1));
        const size_t openingBrace = source.find(u'{', parametersEnd);
        if (openingBrace == JsString::npos) continue;
        const size_t start = openingBrace + 1;
        int depth = 1;
        size_t end = start;
        for (; end < source.size() && depth > 0; ++end) {
            if (source[end] == u'{') ++depth;
            else if (source[end] == u'}') --depth;
        }
        const JsString name = functionMatch->str(source, 1);
        Function fn{source.substr(start, end - 1 - start), std::move(parameters)};
        if (Function* existing = findFunction(name)) *existing = std::move(fn);
        else functionBodies.emplace_back(name, std::move(fn));
        lastIndex = end;
    }

    // new Map(bindings.map(b => [b.name, b.binding])): a later name wins.
    std::map<JsString, double> bindingByName;
    for (const Binding& b : bindings) bindingByName[b.name] = b.binding;

    static const Regex tokenRe(u"[A-Za-z_]\\w*|\\d+\\w*|[{}().,:;<>]", u"g");
    static const Regex identifierRe(u"^[A-Za-z_]\\w*$");
    struct Analysis {
        std::vector<double> used;
        NameSet calls;
    };
    auto analyzeBody = [&](const Function& fn) {
        std::vector<JsString> tokens;
        for (const Match& m : jsre::match_all(tokenRe, fn.body)) tokens.push_back(m.str(fn.body, 0));
        auto token_at = [&](long index) -> const JsString* {
            return index >= 0 && size_t(index) < tokens.size() ? &tokens[size_t(index)] : nullptr;
        };
        auto token_is = [&](long index, const char16_t* text) {
            const JsString* t = token_at(index);
            return t && *t == text;
        };
        // Scopes are shared, as the reference's Sets are: a pending
        // declaration keeps the scope it was made in even after it closes.
        using Scope = std::shared_ptr<std::set<JsString>>;
        std::vector<Scope> scopes{std::make_shared<std::set<JsString>>(fn.parameters.members)};
        std::vector<double> used;
        std::set<double> usedSet;
        NameSet calls;
        std::set<long> forBodyOpens;
        std::vector<size_t> forBodyDepths;
        std::set<long> declarations;
        std::vector<std::pair<JsString, Scope>> pendingDeclarations;
        for (long i = 0; size_t(i) < tokens.size(); ++i) {
            const JsString& token = tokens[size_t(i)];
            if (token == u";") {
                for (const auto& [name, scope] : pendingDeclarations) scope->insert(name);
                pendingDeclarations.clear();
                continue;
            }
            if (token == u"for" && token_is(i + 1, u"(")) {
                int parentheses = 0;
                long end = i + 1;
                for (; size_t(end) < tokens.size(); ++end) {
                    if (tokens[size_t(end)] == u"(") ++parentheses;
                    else if (tokens[size_t(end)] == u")" && --parentheses == 0) break;
                }
                if (token_is(end + 1, u"{")) {
                    scopes.push_back(std::make_shared<std::set<JsString>>());
                    forBodyOpens.insert(end + 1);
                }
                continue;
            }
            if (token == u"{") {
                scopes.push_back(std::make_shared<std::set<JsString>>());
                if (forBodyOpens.contains(i)) forBodyDepths.push_back(scopes.size());
                continue;
            }
            if (token == u"}") {
                const size_t closingDepth = scopes.size();
                if (closingDepth > 1) scopes.pop_back();
                if (!forBodyDepths.empty() && forBodyDepths.back() == closingDepth) {
                    scopes.pop_back();
                    forBodyDepths.pop_back();
                }
                continue;
            }
            if (token == u"let" || token == u"var" || token == u"const") {
                long nameIndex = i + 1;
                if (token == u"var" && token_is(nameIndex, u"<")) {
                    int brackets = 1;
                    for (++nameIndex; size_t(nameIndex) < tokens.size() && brackets > 0; ++nameIndex) {
                        if (tokens[size_t(nameIndex)] == u"<") ++brackets;
                        else if (tokens[size_t(nameIndex)] == u">") --brackets;
                    }
                }
                const JsString* localName = token_at(nameIndex);
                if (localName && !localName->empty() && identifierRe.test(*localName)) {
                    declarations.insert(nameIndex);
                    pendingDeclarations.emplace_back(*localName, scopes.back());
                }
            }
            if (declarations.contains(i)) continue;
            const auto binding = bindingByName.find(token);
            if (binding != bindingByName.end() && !token_is(i - 1, u".") &&
                std::none_of(scopes.begin(), scopes.end(), [&](const Scope& s) { return s->contains(token); })) {
                if (usedSet.insert(binding->second).second) used.push_back(binding->second);
            }
            if (findFunction(token) && token_is(i + 1, u"(") && !token_is(i - 1, u".")) calls.add(token);
        }
        return Analysis{std::move(used), std::move(calls)};
    };

    OrderedMap<JsString, std::vector<double>> entryPointBindings;
    for (const auto& entry : scanEntries(source)) {
        const JsString& entryPoint = entry.name;
        const size_t end = skipParens(source, skipSpace(source, entry.afterName));
        const size_t open = source.find(u'{', end);
        if (open == JsString::npos) continue;
        const size_t startIdx = open + 1;
        int braceCount = 1;
        size_t endIdx = startIdx;
        for (size_t i = startIdx; i < source.size() && braceCount > 0; ++i) {
            if (source[i] == u'{') ++braceCount;
            else if (source[i] == u'}') --braceCount;
            endIdx = i;
        }
        std::vector<Function> reachable;
        const Function* entryFunction = findFunction(entryPoint);
        reachable.push_back({source.substr(startIdx, endIdx - startIdx), entryFunction ? entryFunction->parameters : NameSet{}});
        NameSet visited;
        visited.add(entryPoint);
        std::vector<double> usedBindings;
        std::set<double> usedSet;
        for (size_t index = 0; index < reachable.size(); ++index) {
            const Analysis analysis = analyzeBody(reachable[index]);
            for (double b : analysis.used) {
                if (usedSet.insert(b).second) usedBindings.push_back(b);
            }
            for (const JsString& name : analysis.calls.order) {
                if (visited.has(name)) continue;
                visited.add(name);
                reachable.push_back(*findFunction(name));
            }
        }
        bool replaced = false;
        for (auto& [key, value] : entryPointBindings) {
            if (key == entryPoint) {
                value = usedBindings;
                replaced = true;
            }
        }
        if (!replaced) entryPointBindings.emplace_back(entryPoint, std::move(usedBindings));
    }
    return entryPointBindings;
}

namespace {
std::optional<JsString> extractStructBody(const JsString& clean, const JsString& name) {
    const Regex declaration(u"\\bstruct\\s+" + name + u"\\s*\\{");
    const auto match = declaration.exec(clean);
    if (!match) return std::nullopt;
    const size_t start = match->end();
    size_t depth = 1;
    for (size_t i = start; i < clean.size(); ++i) {
        if (clean[i] == u'{') ++depth;
        else if (clean[i] == u'}' && --depth == 0) return clean.substr(start, i - start);
    }
    return std::nullopt;
}
}  // namespace

size_t countFragmentOutputs(const JsString& source, const JsString& entryPoint) {
    if (entryPoint.empty()) return 1;
    const auto clean = stripComments(source);
    const auto entries = scanEntries(clean);
    const auto entry = std::find_if(entries.begin(), entries.end(), [&](const auto& e) {
        return e.stage == u"fragment" && e.name == entryPoint;
    });
    if (entry == entries.end()) return 1;
    const size_t end = skipParens(clean, skipSpace(clean, entry->afterName));
    if (end == JsString::npos) return 1;
    const auto bodyStart = clean.find(u'{', end);
    if (bodyStart == JsString::npos) return 1;
    const auto result = clean.substr(end, bodyStart - end);
    if (result.find(u"->") == JsString::npos) return 1;
    static const Regex location(u"@location\\s*\\(", u"g");
    if (const auto inlineLocations = jsre::match_all(location, result).size()) return inlineLocations;
    static const Regex resultType(u"->\\s*([A-Za-z_]\\w*)");
    const auto type = resultType.exec(result);
    if (!type) return 1;
    const auto body = extractStructBody(clean, type->str(result, 1));
    return body ? std::max(size_t(1), jsre::match_all(location, *body).size()) : 1;
}

double parseDeclaredUniformBufferSize(const JsString& source) {
    static const Regex bindingRe(u"\\bvar\\s*<\\s*uniform\\s*>\\s+\\w+\\s*:\\s*(\\w+)\\s*;", u"g");
    const auto clean = stripComments(source);
    double largestSize = 0;
    for (const Match& m : jsre::match_all(bindingRe, clean)) {
        const auto name = m.str(clean, 1);
        const auto body = extractStructBody(clean, name);
        if (!body) continue;
        std::set<JsString> visiting{name};
        const double size = computeWgslStructLayout(*body, clean, visiting).size;
        if (size > largestSize) largestSize = size;
    }
    return largestSize;
}

PackedLayout parsePackedUniformLayout(const JsString& source) {
    PackedLayout result;
    if (auto byteLayout = parseWgslStructByteLayout(source)) {
        result.kind = PackedLayout::Kind::Byte;
        result.bytes = std::move(byteLayout->first);
        result.structSize = byteLayout->second;
        return result;
    }
    if (auto named = parseNamedStructLayout(source); !named.empty()) {
        result.kind = PackedLayout::Kind::Slots;
        result.slots = std::move(named);
        return result;
    }
    if (auto params = parseParamsAccessLayout(source); !params.empty()) {
        result.kind = PackedLayout::Kind::Slots;
        result.slots = std::move(params);
        return result;
    }
    if (!contains(source, u"uniforms.data[")) return result;
    static const Regex unpackRe(
        u"(?:let\\s+)?(\\w+)(?:\\s*:\\s*[^\\n=]+)?\\s*=\\s*(?:max\\s*\\([^,]+,\\s*)?(?:i32\\s*\\(\\s*)?uniforms\\.data\\[(\\d+)\\]\\.([xyzw]+)",
        u"g");
    std::vector<SlotField> layout;
    for (const Match& m : jsre::match_all(unpackRe, source)) {
        layout.push_back({m.str(source, 1), parse_digits(m.str(source, 2)), m.str(source, 3)});
    }
    if (layout.empty()) return result;
    sort_slots(layout);
    result.kind = PackedLayout::Kind::Slots;
    result.slots = std::move(layout);
    return result;
}

OrderedMap<JsString, std::optional<JsString>> parseSamplerTextureUses(const JsString& source) {
    const JsString clean = stripComments(source);
    static const Regex samples(u"\\btextureSample\\w*\\s*\\(\\s*(\\w+)\\s*,\\s*(\\w+)\\s*,", u"g");
    OrderedMap<JsString, std::optional<JsString>> names;
    for (const Match& m : jsre::match_all(samples, clean)) {
        const JsString texture = m.str(clean, 1);
        const JsString sampler = m.str(clean, 2);
        auto it = std::find_if(names.begin(), names.end(), [&](const auto& entry) { return entry.first == sampler; });
        if (it == names.end()) names.emplace_back(sampler, texture);
        else if (it->second != texture) it->second = std::nullopt;
    }
    return names;
}

bool hasShaderBindings(const JsString& source) {
    static const Regex re(u"@binding\\s*\\(");
    return re.test(stripComments(source));
}

namespace {

constexpr int kMaxIncludeDepth = 8;

bool is_valid_shared_wgsl_path(const JsString& path) {
    const JsString prefix = u"shared/";
    const JsString suffix = u".wgsl";
    if (path.size() <= prefix.size() + suffix.size()) return false;
    if (path.compare(0, prefix.size(), prefix) != 0) return false;
    if (path.compare(path.size() - suffix.size(), suffix.size(), suffix) != 0) return false;
    for (char16_t c : path) {
        if (c < 0x20 || c == 0x7f || c == u'\\') return false;
    }
    size_t start = 0;
    while (start <= path.size()) {
        const size_t slash = path.find(u'/', start);
        const JsString seg = slash == JsString::npos ? path.substr(start) : path.substr(start, slash - start);
        if (seg.empty() || seg == u"." || seg == u"..") return false;
        if (slash == JsString::npos) break;
        start = slash + 1;
    }
    return true;
}

JsString normalize_lf(const JsString& text) {
    JsString out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == u'\r' && i + 1 < text.size() && text[i + 1] == u'\n') {
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

std::optional<JsString> default_wgsl_resolver(const JsString& target) {
    const std::string key = js_to_utf8(target);
    const CatalogFile* file = shared_wgsl_find(key);
    if (!file) return std::nullopt;
    return normalize_lf(utf8_to_js(file->bytes));
}

JsString expand_includes_impl(const JsString& source, const IncludeResolver& resolver,
                              std::set<JsString>& stack, std::set<JsString>& included,
                              std::map<JsString, JsString>* outDeps, int depth) {
    if (depth > kMaxIncludeDepth) {
        throw JsError(u"ShaderDiagnostic", u"maximum WGSL #include nesting depth exceeded");
    }
    static const Regex anyIncludeStart(u"^[ \\t]*#include(?:$|[^A-Za-z0-9_])");
    static const Regex wholeIncludeLine(u"^[ \\t]*#include[ \\t]+\"([^\"]+)\"[ \\t]*$");
    static const Regex wgslLeadingDirective(u"^[ \\t]*(?:enable|requires)\\b");

    JsString output;
    output.reserve(source.size());
    bool inBlockComment = false;
    size_t pos = 0;
    while (pos < source.size()) {
        size_t end = pos;
        while (end < source.size() && source[end] != u'\n' && source[end] != u'\r') ++end;
        const JsString body = source.substr(pos, end - pos);
        JsString eol;
        if (end < source.size()) {
            if (source[end] == u'\r' && end + 1 < source.size() && source[end + 1] == u'\n') {
                eol = u"\r\n";
                pos = end + 2;
            } else {
                eol.assign(1, source[end]);
                pos = end + 1;
            }
        } else {
            pos = end;
        }

        JsString active;
        bool inString = false;
        for (size_t i = 0; i < body.size();) {
            if (inBlockComment) {
                if (body[i] == u'*' && i + 1 < body.size() && body[i + 1] == u'/') {
                    inBlockComment = false;
                    i += 2;
                } else {
                    ++i;
                }
                continue;
            }
            if (!inString && body[i] == u'/' && i + 1 < body.size() && body[i + 1] == u'*') {
                inBlockComment = true;
                i += 2;
                continue;
            }
            if (!inString && body[i] == u'/' && i + 1 < body.size() && body[i + 1] == u'/') {
                break;
            }
            if (body[i] == u'"') inString = !inString;
            active.push_back(body[i]);
            ++i;
        }

        if (!anyIncludeStart.exec(active)) {
            output += body;
            output += eol;
            continue;
        }

        const auto match = wholeIncludeLine.exec(body);
        if (!match) {
            throw JsError(u"ShaderDiagnostic",
                          u"malformed #include directive; expected whole-line #include \"shared/<name>.wgsl\"");
        }
        const JsString target = match->str(body, 1);
        if (!is_valid_shared_wgsl_path(target)) {
            throw JsError(u"ShaderDiagnostic",
                          u"invalid WGSL #include path '" + target + u"' (expected normalized shared/<name>.wgsl)");
        }
        if (stack.count(target) > 0) {
            throw JsError(u"ShaderDiagnostic",
                          u"cyclic #include '" + target + u"' in WGSL stage");
        }
        if (!included.insert(target).second) {
            throw JsError(u"ShaderDiagnostic",
                          u"duplicate #include '" + target + u"' in WGSL stage");
        }
        const std::optional<JsString> depOpt = resolver ? resolver(target) : default_wgsl_resolver(target);
        if (!depOpt) {
            throw JsError(u"ShaderDiagnostic",
                          u"missing shared WGSL shader '" + target + u"'");
        }
        const JsString dep = normalize_lf(*depOpt);
        // Check non-comment lines inside dep for forbidden leading enable/requires directives.
        {
            bool depInBlock = false;
            size_t dpos = 0;
            while (dpos < dep.size()) {
                size_t dend = dpos;
                while (dend < dep.size() && dep[dend] != u'\n') ++dend;
                const JsString dline = dep.substr(dpos, dend - dpos);
                dpos = dend < dep.size() ? dend + 1 : dend;
                JsString dactive;
                for (size_t k = 0; k < dline.size();) {
                    if (depInBlock) {
                        if (dline[k] == u'*' && k + 1 < dline.size() && dline[k + 1] == u'/') {
                            depInBlock = false;
                            k += 2;
                        } else {
                            ++k;
                        }
                    } else if (dline[k] == u'/' && k + 1 < dline.size() && dline[k + 1] == u'*') {
                        depInBlock = true;
                        k += 2;
                    } else if (dline[k] == u'/' && k + 1 < dline.size() && dline[k + 1] == u'/') {
                        break;
                    } else {
                        dactive.push_back(dline[k++]);
                    }
                }
                if (wgslLeadingDirective.exec(dactive)) {
                    throw JsError(u"ShaderDiagnostic",
                                  u"included WGSL file '" + target + u"' may not contain enable/requires");
                }
            }
        }
        if (outDeps) (*outDeps)[target] = dep;
        stack.insert(target);
        const JsString nested = expand_includes_impl(dep, resolver, stack, included, outDeps, depth + 1);
        stack.erase(target);
        output += nested;
        if (nested.empty() || nested.back() != u'\n') output += eol;
    }
    return output;
}

class Sha256 {
public:
    void update(const uint8_t* data, size_t len) {
        totalBytes_ += len;
        size_t idx = 0;
        if (bufLen_ > 0) {
            const size_t take = std::min(64 - bufLen_, len);
            std::copy_n(data, take, buf_.data() + bufLen_);
            bufLen_ += take;
            idx += take;
            if (bufLen_ == 64) {
                compress(buf_.data());
                bufLen_ = 0;
            }
        }
        while (idx + 64 <= len) {
            compress(data + idx);
            idx += 64;
        }
        if (idx < len) {
            bufLen_ = len - idx;
            std::copy_n(data + idx, bufLen_, buf_.data());
        }
    }

    void update(std::string_view s) {
        update(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }

    void updateU64BE(uint64_t v) {
        uint8_t b[8] = {
            uint8_t((v >> 56) & 0xff), uint8_t((v >> 48) & 0xff),
            uint8_t((v >> 40) & 0xff), uint8_t((v >> 32) & 0xff),
            uint8_t((v >> 24) & 0xff), uint8_t((v >> 16) & 0xff),
            uint8_t((v >> 8) & 0xff),  uint8_t(v & 0xff),
        };
        update(b, 8);
    }

    std::string hexDigest() {
        const uint64_t totalBits = totalBytes_ * 8;
        const uint8_t one = 0x80;
        update(&one, 1);
        uint8_t zero = 0x00;
        while (bufLen_ != 56) update(&zero, 1);
        updateU64BE(totalBits);
        static const char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (uint32_t w : state_) {
            for (int shift = 28; shift >= 0; shift -= 4) {
                out.push_back(kHex[(w >> shift) & 0xf]);
            }
        }
        return out;
    }

private:
    static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

    void compress(const uint8_t block[64]) {
        static constexpr uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(block[i * 4]) << 24) | (uint32_t(block[i * 4 + 1]) << 16)
                 | (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = h + S1 + ch + k[i] + w[i];
            const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
        state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
    }

    std::array<uint32_t, 8> state_ = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    std::array<uint8_t, 64> buf_{};
    size_t bufLen_ = 0;
    uint64_t totalBytes_ = 0;
};

}  // namespace

JsString preprocessIncludes(const JsString& source, const IncludeResolver& resolver) {
    std::set<JsString> stack;
    std::set<JsString> included;
    return expand_includes_impl(source, resolver, stack, included, nullptr, 0);
}

std::string digestIncludes(const JsString& source, const JsString& stagePath, const IncludeResolver& resolver) {
    std::set<JsString> stack;
    std::set<JsString> included;
    std::map<JsString, JsString> deps;
    (void)expand_includes_impl(source, resolver, stack, included, &deps, 0);

    Sha256 sha;
    const char prefix[] = "nm-include-v1";
    sha.update(reinterpret_cast<const uint8_t*>(prefix), sizeof(prefix));  // includes trailing NUL
    const std::string stageUtf8 = js_to_utf8(stagePath);
    sha.updateU64BE(stageUtf8.size());
    sha.update(stageUtf8);
    const std::string sourceUtf8 = js_to_utf8(source);
    sha.updateU64BE(sourceUtf8.size());
    sha.update(sourceUtf8);
    for (const auto& [depKey, depBody] : deps) {
        const std::string k = js_to_utf8(depKey);
        const std::string v = js_to_utf8(depBody);
        sha.updateU64BE(k.size());
        sha.update(k);
        sha.updateU64BE(v.size());
        sha.update(v);
    }
    return sha.hexDigest();
}

namespace {
// Module directives precede all declarations, including injected constants.
// Comment stripping preserves indices and hides semicolons inside comments.
size_t directiveEnd(const JsString& source) {
    const auto clean = stripComments(source);
    static const Regex directive(u"(?:enable|requires|diagnostic)\\b", u"g");
    size_t end = 0;
    for (;;) {
        const size_t start = clean.find_first_not_of(u" \t\r\n\f\v", end);
        if (start == JsString::npos) break;
        const auto match = directive.exec(clean, start);
        if (!match || match->index() != start) break;
        const size_t semi = clean.find(u';', match->end());
        if (semi == JsString::npos) break;
        end = semi + 1;
        // Keep trailing single-line comments together with the directive.
        size_t pos = end;
        while (pos < source.size()) {
            pos = source.find_first_not_of(u" \t\f\v", pos);
            if (pos == JsString::npos) break;
            if (source.compare(pos, 2, u"//") == 0) {
                pos = source.find_first_of(u"\r\n", pos + 2);
                break;
            }
            if (source.compare(pos, 2, u"/*") != 0) break;
            size_t depth = 1;
            pos += 2;
            while (depth && pos < source.size() && source[pos] != u'\n') {
                if (source.compare(pos, 2, u"/*") == 0) { ++depth; pos += 2; }
                else if (source.compare(pos, 2, u"*/") == 0) { --depth; pos += 2; }
                else ++pos;
            }
            if (depth) { pos = JsString::npos; break; }
        }
        if (pos < source.size() && source[pos] == u'\r') ++pos;
        if (pos < source.size() && source[pos] == u'\n') end = pos + 1;
    }
    return end;
}
}  // namespace

JsString injectDefines(const JsString& source, const Value& defines) {
    if (!jsv::truthy(defines)) return source;
    const auto entries = jsv::entries(defines);
    if (entries.empty()) return source;
    JsString injected;
    for (const auto& [key, value] : entries) {
        if (value.is_bool()) {
            injected += u"const " + key + u": bool = " + (value.as_bool() ? u"true" : u"false") + u";\n";
        } else if (value.is_number()) {
            const double n = value.as_number();
            const bool integer = std::isfinite(n) && std::trunc(n) == n;
            injected += u"const " + key + (integer ? u": i32 = " : u": f32 = ") + js_number_to_string(n) + u";\n";
        } else {
            injected += u"const " + key + u" = " + jsv::to_string(value) + u";\n";
        }
    }
    const size_t offset = directiveEnd(source);
    if (!offset) return injected + source;
    const JsString separator = source[offset - 1] == u'\n' ? u"" : u"\n";
    return source.substr(0, offset) + separator + injected + source.substr(offset);
}

Value toValue(const EntryPoints& e) {
    Object out;
    auto opt = [](const std::optional<JsString>& s) { return s ? Value(*s) : Value::null(); };
    out.set(u"vertex", opt(e.vertex));
    out.set(u"fragment", opt(e.fragment));
    out.set(u"compute", opt(e.compute));
    return Value(std::move(out));
}

Value toValue(const std::vector<Binding>& bindings) {
    Array out;
    for (const Binding& b : bindings) {
        Object o;
        o.set(u"group", Value(b.group));
        o.set(u"binding", Value(b.binding));
        o.set(u"type", Value(b.type));
        o.set(u"name", Value(b.name));
        o.set(u"storage", Value(b.storage));
        o.set(u"typeDecl", Value(b.typeDecl));
        out.push_back(Value(std::move(o)));
    }
    return Value(std::move(out));
}

Value toValue(const OrderedMap<JsString, std::vector<double>>& entryPointBindings) {
    Array out;
    for (const auto& [entry, used] : entryPointBindings) {
        Array indices;
        for (double b : used) indices.push_back(Value(b));
        out.push_back(Value(Array{Value(entry), Value(std::move(indices))}));
    }
    return Value(std::move(out));
}

Value toValue(const PackedLayout& layout) {
    if (layout.kind == PackedLayout::Kind::None) return Value::null();
    Array fields;
    if (layout.kind == PackedLayout::Kind::Slots) {
        for (const SlotField& f : layout.slots) {
            Object o;
            o.set(u"name", Value(f.name));
            o.set(u"slot", Value(f.slot));
            o.set(u"components", Value(f.components));
            fields.push_back(Value(std::move(o)));
        }
        return Value(std::move(fields));
    }
    for (const ByteField& f : layout.bytes) {
        Object o;
        o.set(u"name", Value(f.name));
        o.set(u"offset", Value(f.offset));
        o.set(u"size", Value(f.size));
        o.set(u"type", Value(f.type));
        o.set(u"components", Value(f.components));
        fields.push_back(Value(std::move(o)));
    }
    Object out;
    out.set(u"type", Value(u"byte"));
    out.set(u"layout", Value(std::move(fields)));
    out.set(u"structSize", Value(layout.structSize));
    return Value(std::move(out));
}

Value toValue(const OrderedMap<JsString, std::optional<JsString>>& samplerTextures) {
    Array out;
    for (const auto& [sampler, texture] : samplerTextures) {
        out.push_back(Value(Array{Value(sampler), texture ? Value(*texture) : Value::null()}));
    }
    return Value(std::move(out));
}

}  // namespace libnoisemaker::wgsl
