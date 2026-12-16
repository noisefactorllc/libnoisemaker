#pragma once

// lang/enumPaths.js and lang/descriptorEnums.js helpers over a parameter spec,
// shared by the validator and the unparser. A spec names its enum in `enum` or
// `enumPath`, and may carry inline `choices`.

#include "core/edit/jsv.h"
#include "core/lang/effect_registry.h"
#include "core/lang/lexer.h"
#include "core/lang/tokens.h"
#include <cmath>

namespace libnoisemaker {
namespace enum_paths {

// normalizeMemberPath: an array's non-empty trimmed string segments, a
// string's dot segments, a finite number as its single segment; else no path.
inline JsList normalize(const Value& value) {
    if (value.is_number()) {
        if (!std::isfinite(value.as_number())) return {};
        return {jsv::to_string(value)};
    }
    if (!jsv::truthy(value)) return {};
    if (value.is_array()) {
        JsList parts;
        for (const Value& segment : value.as_array())
            if (segment.is_string()) {
                const JsString trimmed = JsText(segment.as_string()).trimmed();
                if (!trimmed.empty()) parts.append(trimmed);
            }
        return parts;
    }
    if (value.is_string()) {
        JsList parts;
        const JsList segments = JsText(value.as_string()).split(u'.', false);
        for (const JsString& segment : segments) {
            const JsString trimmed = JsText(segment).trimmed();
            if (!trimmed.empty()) parts.append(trimmed);
        }
        return parts;
    }
    return {};
}

inline bool starts_with(const JsList& path, const JsList& prefix) {
    if (prefix.empty()) return true;
    if (path.size() < prefix.size()) return false;
    for (int i = 0; i < std::ssize(prefix); ++i)
        if (path.at(i) != prefix.at(i)) return false;
    return true;
}

// A name the DSL reads as one identifier, so the unparser may write it bare.
inline bool is_bare_name(const JsString& name) {
    if (name.empty()) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char16_t c = name[i];
        const bool letter = (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || c == u'_';
        if (i == 0 ? !letter : !(letter || (c >= u'0' && c <= u'9'))) return false;
    }
    // The lexer closes with an EOF token, so a bare name is one IDENT and the
    // end.
    const std::vector<Token> tokens = lexTokens(name);
    if (tokens.empty() || tokens.front().type != TokenType::IDENT || tokens.front().lexeme != name) return false;
    for (std::size_t i = 1; i < tokens.size(); ++i)
        if (tokens[i].type != TokenType::EOF_) return false;
    return true;
}

// descriptorEnumFields: the typed field each descriptor node declares, and the
// enum that gives it meaning.
inline Value descriptor_field(const JsString& node_type, const JsString& field) {
    if (node_type == u"Oscillator" && field == u"oscType") return Value(u"oscKind");
    if (node_type == u"Midi" && field == u"mode") return Value(u"midiMode");
    if (node_type == u"Midi" && field == u"zone") return Value(u"midiZone");
    if (node_type == u"Audio" && field == u"band") return Value(u"audioBand");
    return {};
}

inline bool is_descriptor(const JsString& node_type) {
    return node_type == u"Oscillator" || node_type == u"Midi" || node_type == u"Audio";
}

// parameterChoices: the parameter's own table, independent of same-named
// program bindings. Walks the project registry first, then the standard enums.
inline Value parameter_choices(const Value& enum_path, const Value& choices,
                               const Object& project, const Object& standard) {
    const JsList path = normalize(enum_path);
    if (path.empty()) return choices;
    const JsString& head = path.front();
    const Object* registry = project.has(head) ? &project : standard.has(head) ? &standard : nullptr;
    if (!registry) return choices;
    const Value* table = registry->find(head);
    for (std::size_t i = 1; i < path.size(); ++i) {
        if (!table || !table->is_object()) return choices;
        table = table->as_object().find(path[i]);
        if (!table) return choices;
    }
    return table ? *table : choices;
}

// choiceValue: a table entry's value. A typed entry ({type, value}) answers its
// value; a null entry answers undefined; a group label (name ends with ':') is
// never a choice.
inline Value choice_value(const Value& table, const JsString& name) {
    if (!table.is_object() || name.empty() || name.back() == u':') return Value();
    const Value* entry = table.as_object().find(name);
    if (!entry) return Value();
    if (entry->is_object()) {
        const Value* type = entry->as_object().find(u"type");
        if (type && type->is_string()) {
            if (type->as_string() == u"Number" || type->as_string() == u"Boolean")
                return entry->as_object().find(u"value") ? *entry->as_object().find(u"value") : Value();
        }
    }
    if (entry->is_null() || entry->is_undefined()) return Value();
    return *entry;
}

// bareMemberName: the short name a member may be written with in this slot, or
// undefined. Only shorten a member in the slot that gives it meaning.
inline Value bare_member_name(const Value& member, const Value& enum_path, const Value& choices,
                              const Object& project, const Object& standard) {
    if (!member.is_object()) return Value();
    const Value* type = member.as_object().find(u"type");
    if (!type || !type->is_string() || type->as_string() != u"Member") return Value();
    const Value* path_value = member.as_object().find(u"path");
    if (!path_value || !path_value->is_array()) return Value();
    const Array& path = path_value->as_array();
    if (path.empty() || !path.back().is_string()) return Value();
    const JsString name = path.back().as_string();
    const Value table = parameter_choices(enum_path, choices, project, standard);
    if (!table.is_object() || !is_bare_name(name)) return Value();
    const JsList prefix = normalize(enum_path);
    JsList raw;
    for (const Value& segment : path) raw.append(segment.is_string() ? segment.as_string() : jsv::to_string(segment));
    if (!prefix.empty() && raw.size() == prefix.size() + 1 && starts_with(raw, prefix) &&
        !choice_value(table, name).is_undefined())
        return Value(name);
    if (raw.size() != 2 || !standard.has(raw[0])) return Value();
    const Value* standard_table = standard.find(raw[0]);
    if (!standard_table) return Value();
    const Value value = choice_value(*standard_table, name);
    if (value.is_undefined()) return Value();
    if (jsv::strict_equals(choice_value(table, name), value)) return Value(name);
    for (const JsString& key : table.as_object().keys())
        if (jsv::strict_equals(choice_value(table, key), value) && is_bare_name(key)) return Value(key);
    return Value();
}

// enumAlternatives: the bare names a parameter accepts, in table order.
inline JsString enum_alternatives(const Value& table) {
    if (!table.is_object()) return {};
    std::vector<JsString> names;
    for (const JsString& name : table.as_object().keys()) {
        const Value* entry = table.as_object().find(name);
        if (entry && (entry->is_null() || entry->is_undefined())) continue;
        if (is_bare_name(name)) names.push_back(name);
    }
    JsString out;
    for (const JsString& name : names) { if (!out.empty()) out += u", "; out += name; }
    return out;
}

} // namespace enum_paths
} // namespace libnoisemaker
