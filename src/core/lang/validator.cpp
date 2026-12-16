#include "validator.h"
#include "core/value/js_math.h"
#include "core/value/js_number.h"

#include "arg_values.h"
#include "ast.h"
#include "diagnostics.h"
#include "discrete_int.h"
#include "draws.h"
#include "effect_registry.h"
#include "enum_paths.h"
#include "enums.h"
#include "migration_entries.h"
#include "randomize.h"
#include "shaders_pragma.h"
#include "string_literals.h"
#include "core/js/js_syntax.h"
#include "core/edit/jsv.h"


#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

namespace libnoisemaker {

namespace {

// Resolve names in the active edition, expand parts and assign keys before
// drawing seeded values. Diagnostics retain undefined members internally
// even when ordinary JSON serialization omits them.

const JsSet<JsText>& stateSurfaces() {
    static const JsSet<JsText> s = {
        JsText(u"time"), JsText(u"frame"), JsText(u"mouse"),
        JsText(u"resolution"), JsText(u"seed"), JsText(u"a"),
    };
    return s;
}

const JsSet<JsText>& stateValues() {
    static const JsSet<JsText> s = {
        JsText(u"time"),  JsText(u"frame"),     JsText(u"mouse"), JsText(u"resolution"),
        JsText(u"seed"),  JsText(u"a"),         JsText(u"u1"),    JsText(u"u2"),
        JsText(u"u3"),    JsText(u"u4"),        JsText(u"s1"),    JsText(u"s2"),
        JsText(u"b1"),    JsText(u"b2"),        JsText(u"a1"),    JsText(u"a2"),
        JsText(u"deltaTime"),
    };
    return s;
}

// !! Do not expand -- strict allowlist for string params (reference
// ALLOWED_STRING_PARAMS; effect fields and input-identity fields only).
const JsSet<JsText>& allowedStringParams() {
    static const JsSet<JsText> s = {
        JsText(u"text.text"),
        JsText(u"text.font"),
        JsText(u"text.justify"),
        JsText(u"text.style"),
        JsText(u"midi.name"),
        JsText(u"midi.id"),
        JsText(u"audio.name"),
        JsText(u"audio.id"),
    };
    return s;
}

const JsMap<JsText, JsList>& automationFields() {
    static const JsMap<JsText, JsList> fields = {
        {NodeKind::Oscillator,
         {JsText(u"oscType"), JsText(u"min"), JsText(u"max"),
          JsText(u"speed"), JsText(u"offset"), JsText(u"seed")}},
        {NodeKind::Midi,
         {JsText(u"channel"), JsText(u"mode"), JsText(u"min"),
          JsText(u"max"), JsText(u"sensitivity"), JsText(u"name"),
          JsText(u"id"), JsText(u"cc"), JsText(u"nrpn"),
          JsText(u"zone"), JsText(u"members")}},
        {NodeKind::Audio,
         {JsText(u"band"), JsText(u"min"), JsText(u"max"),
          JsText(u"channel"), JsText(u"name"), JsText(u"id")}},
    };
    return fields;
}

constexpr int kMaxAutomationDepth = 8;

const JsSet<JsText>& surfacePassthroughCalls() {
    static const JsSet<JsText> s = {JsText(u"read")};
    return s;
}

bool isTruthy(const JsValue& v) {
    switch (v.type()) {
        case JsValue::Null:
        case JsValue::Undefined:
            return false;
        case JsValue::Bool:
            return v.toBool();
        case JsValue::Double:
            return v.toDouble() != 0.0 && !std::isnan(v.toDouble());
        case JsValue::String:
            return !v.toString().isEmpty();
        case JsValue::Array:
        case JsValue::Object:
        case JsValue::Function:
            return true;
    }
    return false;
}

JsValue withNegativeZeros(const JsValue& source, const JsValue& copy);

JsValue cloneJson(const JsValue& value) {
    if (!value.isObject() && !value.isArray()) return value;
    return withNegativeZeros(value, json::parse(json::stringify(value.raw())));
}

// JSON writes a negative zero as 0. Put the sign back wherever the source
// held one, so the JSON copy differs from the source in nothing else.
JsValue withNegativeZeros(const JsValue& source, const JsValue& copy) {
    if (source.isArray() && copy.isArray()) {
        const JsArray src = source.toArray();
        JsArray out = copy.toArray();
        for (std::size_t i = 0; i < src.size() && i < out.size(); ++i)
            out.replace(i, withNegativeZeros(src[i], out[i]));
        return JsValue(std::move(out));
    }
    if (source.type() != JsValue::Object || copy.type() != JsValue::Object) return copy;
    if (source.isFunction()) return copy;
    JsObject out = copy.toObject();
    const JsObject src = source.toObject();
    for (auto it = src.constBegin(); it != src.constEnd(); ++it) {
        if (!out.contains(it.key())) continue;
        const JsValue& s = it.value();
        if (s.isDouble() && s.toDouble() == 0.0 && std::signbit(s.toDouble())) {
            out.insert(it.key(), JsValue(-0.0));
        } else {
            out.insert(it.key(), withNegativeZeros(s, out.value(it.key())));
        }
    }
    return JsValue(std::move(out));
}

// Marks the validator leaves on the nodes of a `let` value. They are hidden
// members, so no compiled plan shows one. The reference keeps them through its
// JSON clone as enumerable members and removes them at the end.
const JsText kLetKey(u"_letKey");
const JsText kLetScope(u"_letScope");
const JsText kLetBody(u"_letBody");
const JsText kLetOccurrence(u"_letOccurrence");
const JsText kLetName(u"_letName");
const JsText kLetCounted(u"_letCounted");
const JsList& letMarks() {
    static const JsList marks = {kLetKey, kLetScope, kLetBody, kLetOccurrence, kLetName, kLetCounted};
    return marks;
}
const JsText kLetIdOrigin(u"_letIdOrigin");
// On a call merged from a `let`: how many of its positionals may hold a colour
// that fills r, g and b. Its presence binds the positionals by index.
const JsText kPositionalsByIndex(u"positionalsByIndex");
const JsText kHeldByLet(u"heldByLet");
// What a merged call keeps of the call that was written: the let's name, the
// mark its arguments carry, and what the let itself sets.
const JsText kLetCallName(u"letCallName");
const JsText kLetCallSite(u"letCallSite");
const JsText kLetSkips(u"letSkips");
const JsText kLetDrawOpFromLet(u"letDrawOpFromLet");

const JsText kTypeKey(u"type");
const JsText kNameKey(u"name");
const JsText kArgsKey(u"args");
const JsText kKwargsKey(u"kwargs");
const JsText kLocKey(u"loc");
const JsText kValueKey(u"value");
const JsText kNamespaceKey(u"namespace");
const JsText kVarRefKey(u"_varRef");
const JsText kIdKey(u"_id");
const JsText kSeedKey(u"_seed");
const JsText kDrawOpKey(u"_drawOp");
const JsText kSkipKey(u"_skip");

bool hasMark(const JsObject& node, const JsText& mark) { return !node.value(mark).isUndefined(); }

void copyLetMarks(const JsObject& from, JsObject& to) {
    for (const JsText& mark : letMarks()) {
        if (hasMark(from, mark)) to.define_hidden(mark, from.value(mark));
    }
}

void copyMark(const JsObject& from, JsObject& to, const JsText& mark) {
    if (hasMark(from, mark)) to.define_hidden(mark, from.value(mark));
}

// Reference `{...node}`: the members and the marks, without what the
// reference keeps on the node as a non-enumerable property.
JsObject spreadNode(const JsObject& node) {
    JsObject out;
    for (const JsText& key : node.keys()) out.insert(key, node.value(key));
    copyLetMarks(node, out);
    copyMark(node, out, kPositionalsByIndex);
    return out;
}

// Reference `clone` of a symbol's value: a JSON copy that keeps the let marks.
JsValue restoreLetMarks(const JsValue& source, const JsValue& copy) {
    if (source.isArray() && copy.isArray()) {
        const JsArray from = source.toArray();
        const JsArray to = copy.toArray();
        JsArray out;
        for (size_t i = 0; i < to.size(); ++i) out.append(restoreLetMarks(from[i], to[i]));
        return out;
    }
    if (!source.isObject() || !copy.isObject()) return copy;
    const JsObject from = source.toObject();
    JsObject out = copy.toObject();
    for (const JsText& key : out.keys()) out.insert(key, restoreLetMarks(from.value(key), out.value(key)));
    copyLetMarks(from, out);
    copyMark(from, out, kLetIdOrigin);
    copyMark(from, out, kPositionalsByIndex);
    return out;
}
JsValue cloneSymbol(const JsValue& value) { return restoreLetMarks(value, cloneJson(value)); }

JsObject kwargsOf(const JsObject& node) { return node.value(kKwargsKey).toObject(); }

// A statement, chain or part body item without this write target: null, or
// absent on a chain tail.
bool hasTarget(const JsObject& item, const char16_t* key) {
    const JsValue target = item.value(key);
    return !target.isUndefined() && !target.isNull();
}

// `line:col` of a node's source location, or empty without one.
JsText sourcePosition(const JsValue& node) {
    const JsValue loc = node.isObject() ? node.toObject().value(JsText(u"loc")) : JsValue(JsValue::Undefined);
    if (!loc.isObject()) return JsText();
    return loc.toObject().value(JsText(u"line")).toVariant() + u':' + loc.toObject().value(JsText(u"col")).toVariant();
}

Value completeAutomationAst(const Value& raw, bool clonedAncestor = false) {
    if (raw.is_array()) {
        Array out;
        for (const Value& item : raw.as_array()) out.push_back(completeAutomationAst(item, clonedAncestor));
        return Value(std::move(out));
    }
    if (!raw.is_object()) return raw;
    const Object& source = raw.as_object();
    const Value* type = source.find(u"type");
    const bool cloned = clonedAncestor || source.has(u"_varRef");
    const bool midi = type && type->is_string() && type->as_string() == u"Midi";
    const bool audio = type && type->is_string() && type->as_string() == u"Audio";
    Object out;
    auto put = [&](const char16_t* key, bool optional) {
        if (const Value* value = source.find(key)) out.set(key, completeAutomationAst(*value, cloned));
        else if (optional && !cloned) out.set(key, Value());
    };
    if (midi) {
        put(u"type", false); put(u"channel", true); put(u"mode", false);
        put(u"min", false); put(u"max", false); put(u"sensitivity", false);
        put(u"cc", true); put(u"nrpn", true); put(u"zone", true);
        put(u"members", true); put(u"name", true); put(u"id", true);
        put(u"loc", false);
    } else if (audio) {
        put(u"type", false); put(u"band", false); put(u"min", false); put(u"max", false);
        put(u"channel", true); put(u"name", true); put(u"id", true); put(u"loc", false);
    }
    for (const JsString& key : source.keys()) {
        if (!out.has(key)) out.set(key, completeAutomationAst(*source.find(key), cloned));
    }
    return Value(std::move(out));
}

// value -> [non-empty string segments], or an EMPTY list for "null" (no
// path) -- mirrors normalizeMemberPath's null-collapsing exactly (an
// array with only empty/falsy segments, an empty string, or a value of
// neither array/string/number type, all become "no path"; a plain number
// becomes its single-segment string form).
JsList normalizeMemberPath(const JsValue& value) {
    if (value.isArray()) {
        JsList parts;
        for (const JsValue& seg : value.toArray()) {
            if (seg.isString() && !seg.toString().isEmpty()) parts.append(seg.toString());
        }
        return parts;
    }
    if (value.isString()) {
        JsList parts;
        const JsList segs = value.toString().split(u'.', false);
        for (const JsText& seg : segs) {
            const JsText t = seg.trimmed();
            if (!t.isEmpty()) parts.append(t);
        }
        return parts;
    }
    if (value.isDouble()) {
        return {js::numberToString(value.toDouble())};
    }
    return {};
}

bool pathStartsWith(const JsList& path, const JsList& prefix) {
    if (prefix.isEmpty()) return true;
    if (path.size() < prefix.size()) return false;
    for (int i = 0; i < std::ssize(prefix); ++i) {
        if (path.at(i) != prefix.at(i)) return false;
    }
    return true;
}

JsList applyEnumPrefix(const JsList& path, const JsList& prefix) {
    if (path.isEmpty()) return path;
    if (prefix.isEmpty()) return path;
    if (pathStartsWith(path, prefix)) return path;
    for (int i = 1; i < std::ssize(prefix); ++i) {
        const JsList suffix = prefix.mid(i);
        if (pathStartsWith(path, suffix)) {
            return prefix.mid(0, i) + path;
        }
    }
    return prefix + path;
}

// clamp(value, min, max): min/max only apply when they are PLAIN NUMBERS
// (reference `typeof min === 'number'`) -- an array-valued min/max (vec3
// per-component bounds) never clamps a scalar.
double clampValue(double value, const JsValue& min, const JsValue& max) {
    if (min.isDouble() && value < min.toDouble()) return min.toDouble();
    if (max.isDouble() && value > max.toDouble()) return max.toDouble();
    return value;
}

// Reference resolveEnum walks a path with
// `cur && Object.prototype.hasOwnProperty.call(cur, part)`. Arrays and
// strings have own index properties and an own `length`, so
// `let c = #ff8800` makes `c.value.length` resolve to 4.
std::optional<JsValue> jsOwnProperty(const JsValue& cur, const JsText& key) {
    if (cur.isObject()) {
        const JsObject o = cur.toObject();
        if (o.contains(key)) return o.value(key);
        return std::nullopt;
    }
    if (!cur.isArray() && !cur.isString()) return std::nullopt;
    const std::ptrdiff_t size = cur.isArray() ? cur.toArray().size() : cur.toString().size();
    if (key == JsText(u"length")) return JsValue(static_cast<double>(size));
    // Canonical array index: digits only, no leading zero except "0".
    bool isIndex = !key.isEmpty() && (key.size() == 1 || key.at(0) != u'0');
    for (const char16_t c : key) isIndex = isIndex && c >= u'0' && c <= u'9';
    if (!isIndex) return std::nullopt;
    bool ok = false;
    const long long index = key.toLongLong(&ok);
    if (!ok || index >= size) return std::nullopt;
    if (cur.isArray()) return cur.toArray().at(static_cast<std::ptrdiff_t>(index));
    return JsValue(JsText(cur.toString().at(static_cast<std::ptrdiff_t>(index))));
}

// The reference compiles a Func (`() => expr`) value with
// `new Function('state', `with(state){ return ${src}; }`)` and reports S001
// when that throws. libnoisemaker::js::checkFunctionBody decides the same question for
// V8; input it cannot decide fails loud.
bool funcCompiles(const JsText& src) {
    const js::CheckResult result =
        js::checkFunctionBody(JsText(u"state"), JsText(u"with(state){ return ") + src + JsText(u"; }"));
    if (result.verdict == js::Verdict::Unsupported) {
        throw UnsupportedDsl(JsText(u"Func body not decided (%1): () => %2").arg(result.detail, src.left(50)));
    }
    return result.verdict == js::Verdict::Valid;
}

// `${src?.slice(0, 50) || 'unknown'}` in the reference S001 messages.
JsText funcSnippet(const JsText& src) { return src.isEmpty() ? JsText(u"unknown") : src.left(50); }

JsText nodeType(const JsValue& node) { return node.isObject() ? node.toObject().value(JsText(u"type")).toString() : JsText(); }

// Identity of an object node for the reads-before-let dedup (defined with
// declareVar below).
constexpr char16_t nodeIdentityKey[] = u"_validatorNodeIdentity";
std::optional<size_t> objectIdentity(const JsValue& nodeVal);
Value completeNodeIdentities(const Value& value, size_t& last);

bool isValidElementIdentity(const JsText& id) {
    if (id.isEmpty()) return false;
    const char16_t first = id.at(0);
    if (!((first >= u'A' && first <= u'Z') || (first >= u'a' && first <= u'z'))) {
        return false;
    }
    for (int i = 1; i < static_cast<int>(id.size()); ++i) {
        const char16_t c = id.at(i);
        if (!((c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z') || (c >= u'0' && c <= u'9') || c == u'_')) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------- Validator

class Validator {
public:
    explicit Validator(const EffectRegistry& reg) : reg_(reg) {}

    JsObject run(const JsObject& ast);

private:
    const EffectRegistry& reg_;
    JsArray diagnostics_;
    JsMap<JsText, JsValue> symbols_;
    JsSet<JsText> reportedAutomationCycles_;
    JsList programSearchOrder_;
    int tempIndex_ = 0;
    bool isLegacy1x_ = false;
    // The last identity given to a node (see assignNodeIdentities).
    size_t lastIdentity_ = 0;

    // Element ids (`_id:`), by step number. Duplicates are settled once the
    // whole program is compiled (settleElementIds). Ids inside a part body are
    // a namespace of their own for each use of the part: `scope` is its path.
    struct ElementIdRecord {
        JsText id;
        JsValue at;
        JsText scope;
    };
    std::map<int, ElementIdRecord> elementIdRecords_;
    std::set<int> letIdUses_;
    int letIdOrigins_ = 0;

    // Seeded randomization. A program without a seed directive draws from 0.
    double programSeed_ = 0;
    bool hasSeedDirective_ = false;
    // Whether the program draws anything: a random call, a maybe decision or
    // an inherited seed. A save keeps let names in a program that draws.
    bool draws_ = false;
    // The key scope of the statement being compiled: an `if` branch adds
    // `if_<n>/b<k>`.
    JsList keyScope_;
    // Occurrence names: the elements of each effect name, counted in source
    // order across the program.
    std::map<JsText, int> occurrenceCounts_;
    // Key names in one naming body (the program outside parts, or one part
    // body): the authored ids, written anywhere in it; the ids already
    // claimed, in traversal order; and the other key names given so far.
    struct NamingBody {
        std::set<JsText> authored;
        std::set<JsText> claimed;
        std::set<JsText> given;
    };
    NamingBody namingBody_;
    // The key names of the enclosing uses, outermost first, and whether each
    // has an `_id:`.
    struct UseName {
        JsText name;
        bool hasId = false;
    };
    std::vector<UseName> usePath_;
    int ifCount_ = 0;
    // The source positions of the calls written in a `let`, at any depth:
    // their elements are written in the let, so their steps record no names.
    std::set<JsText> letCallPositions_;
    // Declarations of each `let` name in one key scope.
    std::map<JsText, int> letDeclarations_;
    // A let's key, the key scope it is written in, and its part instance.
    struct LetMarks {
        JsText key;
        JsText scope;
        JsText body;
    };
    // The key of each let that holds effects, by its declaration.
    std::map<size_t, LetMarks> letKeys_;
    // The names each let gives its elements, by the let's key.
    std::map<JsText, std::set<JsText>> letNames_;
    std::set<JsText> reportedLetNames_;
    int letCallSites_ = 0;
    // The key scope of each part instance being compiled, innermost last.
    JsList partScopes_;
    // How far a key carries its own scope: not at all, as an element of a let
    // or a value written in one, or as a value inside an element with `_seed:`.
    enum class Absolute { No, Let, Seed };
    // The key of the value an effect is passed into, while it compiles.
    struct ValueKey {
        JsText key;
        Absolute absolute = Absolute::No;
    };
    std::vector<ValueKey> valueKeys_;
    // The seeds of the enclosing scopes, innermost last, and whether each is
    // inside a `_seed:`, on an element or a use. A value pushes its element's
    // seed scope too, and inherits only inside a `_seed:` or with a seed
    // directive.
    struct SeedScope {
        double seed = 0;
        bool own = false;
    };
    std::vector<SeedScope> seedScopes_;

    // A random `let`: its declaration, its value as written, the substituted
    // value that drew, the part instance it is in, and the random lets it saw.
    using LetScope = std::map<JsText, int>;
    struct LetBinding {
        JsValue decl;
        JsValue written;
        JsValue drawn;
        JsValue useKey;
        LetScope scope;
    };
    std::vector<LetBinding> letBindings_;
    // The binding of each visible name that holds a random value.
    LetScope symbolLets_;
    // The substituted source of each random `let`, by its declaration.
    JsObject letSources_;
    // The compile-time decisions of maybe, use and if, for telling whether a
    // reseed recompiles to other plans.
    JsArray compileDecisions_;

    // Parts, by name. A part is expanded where it is used; its source stays.
    std::map<JsText, JsObject> partDecls_;
    JsList partNames_;
    double statementIndex_ = 0;
    JsList partStack_;
    std::vector<int> partUseIds_;
    int partUseCounter_ = 0;

    // The reference renames a call's deprecated keywords and completes its
    // enum paths in the parser's own nodes, so every place that holds the node
    // shows it. Both are collected here by node and applied to the result.
    std::map<size_t, Value> renamedKwargs_;
    std::map<size_t, JsArray> memberPaths_;

    // What one element of a chain draws under. The elements a migration split
    // from it share it.
    struct ElementDraws {
        JsText occurrence;
        JsText keyName;
        JsText elementKey;
        // The element's key without the scope it is used in, for a value
        // written where a let is called.
        JsText elementKeyHere;
        double callSeed = 0;
        bool restartsKeys = false;
        bool absoluteKey = false;
        Absolute absoluteKind = Absolute::No;
    };
    using SplitOrigins = std::map<JsText, ElementDraws>;
    // Identifier nodes that already have their S003 for a read before the let
    std::unordered_set<size_t> readsBeforeLet_;
    // The names of the top-level lets that come after the current statement
    std::set<JsText> pendingLets_;

    // -------------------------------------------------- diagnostics
    void pushDiag(const JsText& code, const JsValue& node, const JsText& message = JsText());
    bool finiteArg(const ParamDef& def, const JsValue& node, const JsObject& call);
    void pushUnusableArg(const ParamDef& def, const JsValue& node, const JsObject& call);
    static JsValue extractIdentifierName(const JsValue& node);

    // -------------------------------------------------- enum / symbol resolution
    JsValue resolveEnum(const JsList& path);
    std::optional<double> enumNumber(const JsList& path);
    bool canResolveOpName(const JsText& name);
    JsValue resolveCall(const JsObject& call);
    static JsValue firstChainCall(const JsValue& node);
    JsValue getStarterInfo(const JsValue& node);
    bool isStarterChain(const JsValue& node);
    JsValue substitute(const JsValue& node, const JsList& resolving = {});
    void declareVar(const JsObject& v);
    void setSymbolLet(const JsText& name, std::optional<int> binding);
    bool readsRandomLet(const JsValue& node) const;
    void reportReadsBeforeLet(const JsValue& node);
    static JsValue buildNamespaceSnapshot(const JsValue& callNamespace);

    // -------------------------------------------------- seeded draws
    double scopeSeed() const { return seedScopes_.empty() ? programSeed_ : seedScopes_.back().seed; }
    bool inOwnSeed() const { return !seedScopes_.empty() && seedScopes_.back().own; }
    JsText partScope() const { return partScopes_.isEmpty() ? JsText() : partScopes_.last(); }
    JsText scopedKey(const std::vector<JsString>& segments) const;
    JsList choicesFor(const JsValue& effect, const JsValue& param);
    // Resolve the random calls in a value written at `key`. Returns the
    // resolved value, or Undefined after reporting an error.
    JsValue resolveRandomAt(JsValue& node, const JsText& key, double seed, bool absolute = false,
                            const JsText& nonFiniteCode = JsText());
    JsValue resolveRandomAt(JsValue& node, const JsText& key) { return resolveRandomAt(node, key, scopeSeed()); }
    bool maybeDecision(const JsObject& node, const JsText& maybeKey);
    void recordDecision(const char16_t* kind, const JsText& key, const JsValue& outcome);
    std::optional<double> ownSeed(const JsObject& kwargs, const JsValue& element, bool atValue);

    // -------------------------------------------------- parts
    std::optional<JsObject> resolvePartTarget(const JsObject& use, const JsText& useKey);
    // Declares one of the part's lets, or the argument that replaces it.
    using DeclareLet = std::function<void(const JsObject&)>;
    using PartBody = std::function<void(const JsArray& items, const DeclareLet& declare)>;
    void withPart(const JsObject& decl, const JsObject& use, const JsText& useKey, const PartBody& body);
    JsText useKeyName(const JsObject& use);
    JsValue partUseKey() const;

    // -------------------------------------------------- element names
    JsText opNameOf(const JsObject& call) const;
    static JsText validDrawOrigin(const JsObject& call, const JsText& op);
    JsText occurrenceOf(const JsObject& call) const;
    JsText nextOccurrence(const JsText& effectName);
    JsText keyNameFor(const JsText& occurrence, const JsValue& idNode, const JsValue& at);
    JsText letKeyName(const JsObject& call, const JsValue& idNode, const JsValue& at);
    JsText letKeyOf(const JsText& name, const char16_t* kind);
    void reportLetName(const JsValue& at, const JsText& name, const JsText& message);
    static void collectAuthoredIds(const JsValue& node, std::set<JsText>& ids);
    void recordLetCalls(const JsValue& node);
    bool writtenInLet(const JsValue& value) const;
    bool isEffectValue(const JsValue& node);
    JsObject markEffectValues(JsObject call);
    JsValue markLetElements(const JsValue& node, const LetMarks& marks);
    void nameLetElements(JsArray& calls, const std::vector<size_t>& own, const LetMarks& marks);
    JsValue nameLetArgument(const JsValue& node, const LetMarks& marks);
    JsValue markLetValue(const JsValue& node);
    JsValue markLetIds(const JsValue& node);
    void rejectValueId(const JsValue& node);
    void resolveElementId(const JsValue& idNode, const JsValue& element, JsObject& args,
                          std::optional<ElementIdRecord>& record);
    JsArray settleElementIds(const JsArray& plans);

    // -------------------------------------------------- control flow
    JsValue evalExpr(const JsValue& node);
    JsValue evalCondition(const JsValue& node);
    JsArray compileBlock(const JsValue& body);
    void rewindTemps(int temp);

    // -------------------------------------------------- statement / chain compilation
    JsValue compileStmt(const JsObject& stmt); // Undefined => produced nothing
    JsObject compileIf(const JsObject& stmt);
    JsObject compileChainStatement(const JsObject& stmt);
    int processChain(JsArray& chain, const JsArray& calls, int input, bool allowStarterless,
                      const JsText& writeName, SplitOrigins* splitOrigins = nullptr);

    // -------------------------------------------------- surfaces
    static JsValue toSurface(const JsValue& arg);
    JsValue callToSurface(const JsValue& node);
    static JsValue make3dRef(const JsValue& node, const JsText& defaultKind);
    static JsText surfaceName(const JsValue& node);

    // -------------------------------------------------- argument resolution
    // One parameter's argument: a keyword or positional node, or the component
    // of a positional hex colour that splats over r, g and b.
    struct Binding {
        const ParamDef* def = nullptr;
        JsValue node;
        // The positional it comes from, or -1.
        std::ptrdiff_t position = -1;
        JsValue splat;
    };
    struct Bindings {
        std::vector<Binding> bound;
        // How many positionals the parameters took.
        size_t consumed = 0;
    };
    Bindings bindArguments(const JsObject& call, const std::vector<ParamDef>& params, const JsObject* kwargs);
    // An element being compiled, and what its step records beside its args.
    struct Element {
        JsObject call;
        JsObject original;
        JsText opName;
        const OpSpec* spec = nullptr;
        ElementDraws draws;
        // The op its `_drawOp:` names, and whether the element was split from it.
        JsText originOp;
        bool splitStep = false;
        std::optional<double> seed;
        // Whether seeds the program did not set inherit the scope's seed.
        bool inherits = false;
        bool takesInput = false;

        JsObject args;
        Bindings bindings;
        JsObject argSources;
        JsObject randomSources;
        JsArray authoredSeeds;
        JsObject inheritedSeeds;
        JsArray authoredInputs;
        JsObject resolvedKwargs;
        std::optional<ElementIdRecord> id;

        JsText paramKey(const JsText& name) const;
    };
    // Reference 29e76468 validator.js isOwnChoice: a bare name the parameter
    // defines itself, as an inline choice or a member of its enum, means that
    // value even where it shadows a state value such as `seed` or `a`. The
    // unparser writes choices by bare name, so `geometry: seed` and
    // `channel: a` must read back as written.
    bool isOwnChoice(const ParamDef& def, const JsText& name);
    Value choicesTable(const ParamDef& def) const;
    void unknownChoice(const JsValue& node, const ParamDef& def, const JsText& code = JsText(u"S003"));
    int compileElement(JsArray& chain, const JsObject& original, int current, bool allowStarterless,
                       const JsText& writeName, SplitOrigins& splitOrigins);
    void nameElement(Element& element, bool heldByLet, SplitOrigins& splitOrigins);
    void resolveArgs(JsArray& chain, Element& element, const JsText& writeName);
    void resolveMetaArgs(Element& element, const JsObject& kw, const std::vector<const ParamDef*>& inheritable,
                         JsSet<JsText>& seen);
    void recordLetCall(const Element& element, JsObject& step);
    void recordSourceCall(const Element& element, JsObject& step);
    void resolveSurfaceArg(JsArray& chain, const ParamDef& def, const JsValue& node, Element& element,
                            const JsText& writeName);
    void resolveColorArg(const ParamDef& def, const JsValue& node, const JsObject& call, JsObject& args,
                          const JsText& argKey);
    void resolveVecArg(const ParamDef& def, const JsValue& node, const JsObject& call, JsObject& args,
                        const JsText& argKey, int n);
    void resolveBooleanArg(const ParamDef& def, const JsValue& node, const JsObject& call, JsObject& args,
                            const JsText& argKey);
    void resolveMemberArg(const ParamDef& def, const JsValue& node, const JsObject& call, JsObject& args,
                           const JsText& argKey, JsList* selectedPath);
    void resolveVolumeOrGeometryArg(const ParamDef& def, const JsValue& node, JsObject& args,
                                     const JsText& argKey, const JsText& kind);
    void resolveStringArg(const ParamDef& def, const JsValue& node, const JsText& opName,
                           const JsObject& original, JsObject& args, const JsText& argKey);
    void resolveNumericArg(const ParamDef& def, const JsValue& node, const JsObject& call, const OpSpec& spec,
                            JsObject& args, const JsText& argKey, double callSeed);
    struct AutomationNumberOptions {
        bool allowBoolean = false;
        bool allowAutomation = false;
        bool allowMember = true;
        bool clamp01 = false;
        bool integer = false;
        std::optional<double> minimum;
        std::optional<double> maximum;
        bool* invalid = nullptr;
    };
    JsValue resolveAutomationEnum(const JsValue& node, const JsText& enumName,
                                     const JsValue& fallback, const JsSet<int>& validValues,
                                     const JsText& descriptorName, const JsText& fieldName);
    JsValue resolveAutomationString(const JsValue& node, const JsText& descriptorName,
                                       const JsText& fieldName);
    JsValue resolveAutomationNumber(const JsValue& node, const JsText& descriptorName,
                                       const JsText& fieldName, const JsValue& fallback,
                                       AutomationNumberOptions options, int depth = 0);
    JsValue compileAutomationDescriptor(const JsObject& node, int depth = 0);

    // -------------------------------------------------- result
    Value applyNodeEdits(const Value& value) const;
    JsArray letBindingTable() const;
    static JsObject scopeObject(const LetScope& scope);
};

// ---------------------------------------------------------------- diagnostics

JsValue Validator::extractIdentifierName(const JsValue& nodeVal) {
    if (!nodeVal.isObject()) return JsValue(JsValue::Undefined);
    const JsObject node = nodeVal.toObject();
    const JsValue typeValue = node.value(JsText(u"type"));
    const JsText t = typeValue.toString();
    if (t == NodeKind::Ident) return node.value(JsText(u"name"));
    if (t == NodeKind::Member && node.value(JsText(u"path")).isArray()) {
        JsList segs;
        for (const JsValue& s : node.value(JsText(u"path")).toArray()) segs.append(s.toString());
        return segs.join(u'.');
    }
    if (t == NodeKind::Call) return node.value(JsText(u"name"));
    if (t == NodeKind::Func && isTruthy(node.value(JsText(u"src")))) {
        const JsText src = node.value(JsText(u"src")).toString();
        return JsText(u"{%1%2}").arg(src.left(30), src.size() > 30 ? JsText(u"...") : JsText());
    }
    if (isTruthy(node.value(JsText(u"name")))) return node.value(JsText(u"name"));
    if (isTruthy(node.value(JsText(u"value")))) {
        const JsValue v = node.value(JsText(u"value"));
        return v.isDouble() ? js::numberToString(v.toDouble()) : v.toVariant().toString();
    }
    return JsText(u"[%1]").arg(typeValue.isString() && isTruthy(typeValue) ? typeValue.toString() : JsText(u"unknown"));
}

void Validator::pushDiag(const JsText& code, const JsValue& nodeVal, const JsText& message) {
    // An identifier node that already has its S003 for a read before the let
    // gets no other diagnostic.
    const auto identity = objectIdentity(nodeVal);
    if (identity && readsBeforeLet_.contains(*identity)) return;
    const JsText msg = message.isEmpty() ? JsText(diagDefaultMessage(code)) : message;
    const JsValue identName = extractIdentifierName(nodeVal);
    const JsText identText = identName.isUndefined() ? JsText() : identName.toVariant();
    JsText enriched = msg;
    if (isTruthy(identName) && !msg.contains(identText) && !msg.contains(u'\'')) {
        enriched = JsText(u"%1: '%2'").arg(msg, identText);
    }

    Object diag;
    diag.set(u"code", code);
    diag.set(u"message", enriched);
    diag.set(u"severity", diagSeverity(code));
    // The reference object literal always owns nodeId, including undefined.
    const JsObject node = nodeVal.toObject();
    diag.set(u"nodeId", node.value(JsText(u"id")).raw());
    // location: {line, column} if loc is present (upstream e5bd2013).
    const JsValue locVal = node.value(JsText(u"loc"));
    if (locVal.isObject()) {
        const JsObject loc = locVal.toObject();
        JsObject location;
        location.insert(JsText(u"line"), loc.value(JsText(u"line")));
        JsValue colVal = loc.value(JsText(u"column"));
        if (colVal.isNull() || colVal.isUndefined()) {
            colVal = loc.value(JsText(u"col"));
        }
        if (colVal.isDouble()) {
            location.insert(JsText(u"column"), colVal.toInt());
        }
        diag.set(u"location", location.raw());
    }
    if (isTruthy(identName)) diag.set(u"identifier", identName.raw());
    diagnostics_.append(Value(std::move(diag)));
}

// ---------------------------------------------------------------- enum resolution

JsValue Validator::resolveEnum(const JsList& path) {
    if (path.isEmpty()) return JsValue(JsValue::Undefined);
    const JsText head = path.first();
    JsValue cur;
    if (symbols_.contains(head)) {
        cur = symbols_.value(head);
        const JsText t = nodeType(cur);
        if (t == NodeKind::Number || t == NodeKind::Boolean) {
            cur = cur.toObject().value(JsText(u"value"));
        }
    } else {
        cur = reg_.enums().tryGetHead(head);
        if (cur.isUndefined()) return JsValue(JsValue::Undefined);
    }
    for (int i = 1; i < std::ssize(path); ++i) {
        if (!isTruthy(cur)) return JsValue(JsValue::Undefined);
        const std::optional<JsValue> next = jsOwnProperty(cur, path.at(i));
        if (!next) return JsValue(JsValue::Undefined);
        cur = *next;
    }
    if (cur.isObject()) {
        const JsText t = cur.toObject().value(JsText(u"type")).toString();
        if (t == JsText(u"Number") || t == JsText(u"Boolean")) {
            return cur.toObject().value(JsText(u"value"));
        }
    }
    return cur;
}

bool Validator::canResolveOpName(const JsText& name) {
    for (const JsText& ns : programSearchOrder_) {
        if (reg_.getOp(ns + u'.' + name) != nullptr) return true;
    }
    return false;
}

// A call written with both positional and keyword arguments. A call merged
// from a `let` has both too, but is not written this way.
bool isWrittenMixed(const JsObject& call) {
    return !hasMark(call, kPositionalsByIndex) && !call.value(kArgsKey).toArray().isEmpty()
        && !kwargsOf(call).isEmpty();
}

// The call a `let` name stands for: the let's call with the arguments written
// here appended or replacing the let's, or a call of the op it is an alias of.
JsValue Validator::resolveCall(const JsObject& call) {
    const JsText name = call.value(kNameKey).toString();
    if (!symbols_.contains(name)) return call;
    const JsValue val = symbols_.value(name);
    if (nodeType(val) == NodeKind::Ident) {
        JsObject renamed = spreadNode(call);
        renamed.insert(kNameKey, val.toObject().value(kNameKey));
        copyMark(call, renamed, kHeldByLet);
        return renamed;
    }
    if (nodeType(val) != NodeKind::Call) return call;

    const JsObject held = val.toObject();
    const JsArray heldArgs = held.value(kArgsKey).toArray();
    const JsObject heldKwargs = kwargsOf(held);
    const JsObject callKwargs = kwargsOf(call);
    // The arguments written where the let is called carry the call's mark, so
    // its step can tell them from the let's own.
    const int site = ++letCallSites_;
    const auto written = [&](const JsValue& argument) -> JsValue {
        if (!argument.isObject()) return argument;
        JsObject node = argument.toObject();
        node.define_hidden(kLetCallSite, site);
        return node;
    };
    JsArray args = heldArgs;
    for (const JsValue& argument : call.value(kArgsKey).toArray()) args.append(written(argument));
    JsObject kwargs;
    for (const JsText& key : heldKwargs.keys()) kwargs.insert(key, heldKwargs.value(key));
    for (const JsText& key : callKwargs.keys()) kwargs.insert(key, written(callKwargs.value(key)));
    const bool hasKwargs = held.value(kKwargsKey).isObject() || call.value(kKwargsKey).isObject();

    JsObject merged{{kTypeKey, NodeKind::Call}, {kNameKey, held.value(kNameKey)}, {kArgsKey, args}};
    if (isTruthy(held.value(kNamespaceKey))) merged.insert(kNamespaceKey, held.value(kNamespaceKey));
    // Keywords and positionals that meet only through this merge are not a
    // call in the mixed form: neither part is written that way, so the
    // positionals bind by index. A stored colour still supplies r/g/b when
    // later keywords override it. Positionals added after a parameter keyword
    // bind only their indexed slot. Meta keywords bind no slot.
    if (hasKwargs && !args.isEmpty() && !isWrittenMixed(held) && !isWrittenMixed(call)) {
        const JsList heldKeys = heldKwargs.keys();
        const bool hasBoundKeyword = std::any_of(heldKeys.begin(), heldKeys.end(), [](const JsText& key) {
            return key != kSkipKey && key != kIdKey && key != kSeedKey && key != kDrawOpKey;
        });
        double colorSplatLimit = static_cast<double>(args.size());
        if (hasBoundKeyword) {
            colorSplatLimit = held.value(kPositionalsByIndex).toDouble(static_cast<double>(heldArgs.size()));
        }
        merged.define_hidden(kPositionalsByIndex, colorSplatLimit);
    }
    copyLetMarks(held, merged);
    merged.define_hidden(kLetCallName, name);
    merged.define_hidden(kLetCallSite, site);
    const JsValue heldSkip = heldKwargs.value(kSkipKey);
    if (nodeType(heldSkip) == NodeKind::Boolean && heldSkip.toObject().value(kValueKey).toBool()) {
        merged.define_hidden(kLetSkips, true);
    }
    if (heldKwargs.contains(kDrawOpKey) && !callKwargs.contains(kDrawOpKey)) {
        merged.define_hidden(kLetDrawOpFromLet, true);
    }
    // The let's call, applied where the let's name is called: its element is
    // written in the let (see substitute).
    merged.define_hidden(kHeldByLet, true);
    if (call.contains(kLocKey)) merged.insert(kLocKey, call.value(kLocKey));
    else if (held.contains(kLocKey)) merged.insert(kLocKey, held.value(kLocKey));
    if (hasKwargs) merged.insert(kKwargsKey, kwargs);
    if (isTruthy(call.value(kNamespaceKey))) merged.insert(kNamespaceKey, call.value(kNamespaceKey));
    else if (isTruthy(held.value(kNamespaceKey))) merged.insert(kNamespaceKey, held.value(kNamespaceKey));
    return merged;
}

JsValue Validator::firstChainCall(const JsValue& node) {
    if (!node.isObject()) return JsValue(JsValue::Undefined);
    const JsObject o = node.toObject();
    const JsText t = o.value(JsText(u"type")).toString();
    if (t == NodeKind::Call) return node;
    if (t == NodeKind::Chain) {
        const JsArray chain = o.value(JsText(u"chain")).toArray();
        if (!chain.isEmpty() && nodeType(chain.first()) == NodeKind::Call) return chain.first();
    }
    return JsValue(JsValue::Undefined);
}

// {call,index} of the first STARTER op in the chain, or Undefined. NOTE:
// the QUERY name here is the call's BARE name UNLESS its namespace was
// explicitly resolved (from()) -- see file header re: isStarterOp's
// bare-name limitation, ported bug-for-bug.
JsValue Validator::getStarterInfo(const JsValue& node) {
    if (!node.isObject()) return JsValue(JsValue::Undefined);
    const JsObject o = node.toObject();
    const JsText t = o.value(JsText(u"type")).toString();
    auto queryName = [](const JsObject& call) {
        JsText name = call.value(JsText(u"name")).toString();
        const JsValue ns = call.value(JsText(u"namespace"));
        if (ns.isObject() && isTruthy(ns.toObject().value(JsText(u"resolved")))) {
            name = ns.toObject().value(JsText(u"resolved")).toString() + u'.' + name;
        }
        return name;
    };
    if (t == NodeKind::Call) {
        if (reg_.isStarterOp(queryName(o))) {
            JsObject info;
            info.insert(JsText(u"call"), o);
            info.insert(JsText(u"index"), 0);
            return info;
        }
        return JsValue(JsValue::Undefined);
    }
    if (t == NodeKind::Chain) {
        const JsArray chain = o.value(JsText(u"chain")).toArray();
        for (int i = 0; i < std::ssize(chain); ++i) {
            if (nodeType(chain.at(i)) == NodeKind::Call && reg_.isStarterOp(queryName(chain.at(i).toObject()))) {
                JsObject info;
                info.insert(JsText(u"call"), chain.at(i));
                info.insert(JsText(u"index"), i);
                return info;
            }
        }
    }
    return JsValue(JsValue::Undefined);
}

bool Validator::isStarterChain(const JsValue& node) {
    if (nodeType(node) != NodeKind::Chain) return false;
    const JsValue info = getStarterInfo(node);
    return info.isObject() && info.toObject().value(JsText(u"index")).toInt(-1) == 0;
}

JsValue Validator::substitute(const JsValue& nodeVal, const JsList& resolving) {
    if (!nodeVal.isObject()) return nodeVal;
    const JsObject node = nodeVal.toObject();
    const JsText t = node.value(JsText(u"type")).toString();
    if (t == NodeKind::Ident) {
        const JsText name = node.value(JsText(u"name")).toString();
        if (resolving.contains(name)) {
            const int cycleStart = resolving.indexOf(name);
            JsList cycle = resolving.mid(cycleStart);
            cycle.append(name);
            const JsText cycleKey = cycle.join(JsText(u" -> "));
            if (!reportedAutomationCycles_.contains(cycleKey)) {
                reportedAutomationCycles_.insert(cycleKey);
                pushDiag(JsText(u"S001"), node,
                         JsText(u"Automation cycle detected: %1").arg(cycleKey));
            }
            JsObject invalid(ast::number(0).native());
            invalid.insert(JsText(u"_automationInvalid"), true);
            return invalid;
        }
    }
    if (t == NodeKind::Ident && symbols_.contains(node.value(JsText(u"name")).toString())) {
        const JsText name = node.value(JsText(u"name")).toString();
        JsList nestedResolving = resolving;
        nestedResolving.append(name);
        JsValue result = substitute(cloneSymbol(applyNodeEdits(symbols_.value(name).raw())), nestedResolving);
        // Marks the substituted node as having come from a variable
        // reference -- resolveNumericArg's Number/Boolean case and
        // compileAutomationDescriptor both read this back (verified against the
        // oracle: `let o = osc(...); noise(scaleX: o)` embeds `_varRef`
        // BOTH at the Oscillator value's top level AND nested inside its
        // `_ast` copy, because the mutation happens on the shared node
        // object here, before compileAutomationDescriptor captures it as `_ast`).
        if (result.isObject()) {
            JsObject r = result.toObject();
            r.insert(JsText(u"_varRef"), node.value(JsText(u"name")));
            result = r;
        }
        return result;
    }
    if (t == NodeKind::Random) {
        // The copy keeps its node's identity, which stands for the reference's
        // `_origin`: a pin writes the call wherever the program holds it.
        JsObject mapped = node;
        JsArray args;
        for (const JsValue& argument : node.value(kArgsKey).toArray()) args.append(substitute(argument, resolving));
        mapped.insert(kArgsKey, args);
        if (node.value(kKwargsKey).isObject()) {
            const JsObject source = kwargsOf(node);
            JsObject kwargs;
            for (const JsText& key : source.keys()) kwargs.insert(key, substitute(source.value(key), resolving));
            mapped.insert(kKwargsKey, kwargs);
        }
        if (!objectIdentity(nodeVal)) mapped.define_hidden(nodeIdentityKey, static_cast<double>(++lastIdentity_));
        return mapped;
    }
    if (t == NodeKind::Binary || t == NodeKind::Unary) {
        JsObject mapped = node;
        for (const char16_t* operand : {u"left", u"right", u"arg"}) {
            if (node.contains(operand)) mapped.insert(operand, substitute(node.value(operand), resolving));
        }
        return mapped;
    }
    if (automationFields().contains(t)) {
        JsObject mapped = node;
        for (const JsText& field : automationFields().value(t)) {
            if (!node.value(field).isUndefined()) mapped.insert(field, substitute(node.value(field), resolving));
        }
        return mapped;
    }
    const auto mapCall = [&](const JsObject& call) -> JsValue {
        if (!call.value(kArgsKey).isArray()) {
            throw JsError(u"TypeError", u"Cannot read properties of undefined (reading 'map')");
        }
        JsArray args;
        for (const JsValue& argument : call.value(kArgsKey).toArray()) args.append(substitute(argument, resolving));
        JsObject mapped{{kTypeKey, NodeKind::Call}, {kNameKey, call.value(kNameKey)}, {kArgsKey, args}};
        if (call.contains(kLocKey)) mapped.insert(kLocKey, call.value(kLocKey));
        if (isTruthy(call.value(kNamespaceKey))) mapped.insert(kNamespaceKey, call.value(kNamespaceKey));
        copyMark(call, mapped, kPositionalsByIndex);
        copyLetMarks(call, mapped);
        // A call that comes from a let: its element is written in the let. The
        // mark stays when the call is substituted again, as an argument value
        // is.
        if (!resolving.isEmpty() || hasMark(call, kHeldByLet)) mapped.define_hidden(kHeldByLet, true);
        if (call.value(kKwargsKey).isObject()) {
            const JsObject source = kwargsOf(call);
            JsObject kwargs;
            for (const JsText& key : source.keys()) kwargs.insert(key, substitute(source.value(key), resolving));
            mapped.insert(kKwargsKey, kwargs);
        }
        return resolveCall(mapped);
    };
    if (t == NodeKind::Chain) {
        JsArray mapped;
        for (const JsValue& link : node.value(u"chain").toArray()) {
            mapped.append(nodeType(link) == NodeKind::Call ? mapCall(link.toObject()) : substitute(link, resolving));
        }
        return JsObject{{kTypeKey, NodeKind::Chain}, {u"chain", mapped}};
    }
    if (t == NodeKind::Call) return mapCall(node);
    return nodeVal;
}

// ---------------------------------------------------------------- seeded draws

JsText Validator::scopedKey(const std::vector<JsString>& segments) const {
    std::vector<JsString> all(keyScope_.begin(), keyScope_.end());
    all.insert(all.end(), segments.begin(), segments.end());
    return draws::joinKey(all);
}

// The choices of an effect's parameter, for choices().
JsList Validator::choicesFor(const JsValue& effect, const JsValue& param) {
    const JsObject node = effect.toObject();
    JsList path;
    JsList candidates;
    if (nodeType(effect) == NodeKind::Member && node.value(u"path").toArray().size() == 2) {
        for (const JsValue& segment : node.value(u"path").toArray()) path.append(segment.toString());
        candidates.append(path.join(u'.'));
    } else if (nodeType(effect) == NodeKind::Ident) {
        path.append(node.value(kNameKey).toString());
        for (const JsText& ns : programSearchOrder_) {
            const JsText candidate = ns + u'.' + path.first();
            if (reg_.getOp(candidate)) candidates.append(candidate);
        }
        if (candidates.size() > 1) {
            throw RandomCallError{effect, u"choices(): effect name '" + path.first() + u"' is ambiguous: "
                                              + candidates.join(JsString(u", "))};
        }
    } else {
        throw RandomCallError{effect, u"choices() requires an effect name"};
    }
    const JsText effectName = path.join(u'.');
    const OpSpec* spec = candidates.isEmpty() ? nullptr : reg_.getOp(candidates.first());
    if (!spec) throw RandomCallError{effect, u"choices(): unknown effect '" + effectName + u"'"};
    if (nodeType(param) != NodeKind::Ident) throw RandomCallError{param, u"choices() requires a parameter name"};
    const JsText paramName = param.toObject().value(kNameKey).toString();
    const auto def = std::find_if(spec->args.begin(), spec->args.end(),
                                  [&](const ParamDef& candidate) { return candidate.name == paramName; });
    if (def == spec->args.end()) {
        throw RandomCallError{param, u"choices(): effect '" + effectName + u"' has no parameter named '" + paramName + u"'"};
    }
    JsList names;
    if (def->hasChoices()) {
        for (const JsText& choice : def->choicesObject().keys()) {
            if (!choice.endsWith(u':')) names.append(choice);
        }
    }
    if (names.isEmpty()) {
        throw RandomCallError{param, u"choices(): parameter '" + paramName + u"' of '" + effectName + u"' has no choices"};
    }
    return names;
}

JsValue Validator::resolveRandomAt(JsValue& node, const JsText& key, double seed, bool absolute,
                                   const JsText& nonFiniteCode) {
    draws_ = true;
    RandomContext ctx;
    ctx.seed = seed;
    ctx.key = absolute ? key : scopedKey({key});
    ctx.isShadowed = [this](const JsText& name) { return symbols_.contains(name); };
    ctx.choicesFor = [this](const JsValue& effect, const JsValue& param) { return choicesFor(effect, param); };
    try {
        return resolveRandom(node, ctx);
    } catch (const RandomCallError& error) {
        const JsText code = error.nonFinite && !nonFiniteCode.isEmpty() ? nonFiniteCode : error.code;
        pushDiag(code, isTruthy(error.node) ? error.node : node, error.message);
        return JsValue(JsValue::Undefined);
    }
}

// The whole number a `_seed:` keyword gives, or nothing after a diagnostic.
std::optional<double> Validator::ownSeed(const JsObject& kwargs, const JsValue& element, bool atValue) {
    const JsValue node = kwargs.value(kSeedKey);
    if (node.isUndefined()) return std::nullopt;
    if (containsRandom(node)) {
        pushDiag(u"S013", element, u"A random call cannot set _seed: it must be a literal");
        return std::nullopt;
    }
    const double seed = node.toObject().value(kValueKey).toDouble(-1);
    if (nodeType(node) != NodeKind::Number || std::trunc(seed) != seed || seed < 0 || seed > 4294967295.0) {
        const bool located = atValue && isTruthy(node.toObject().value(kLocKey));
        pushDiag(u"S012", located ? node : element, u"_seed must be a whole number from 0 to 4294967295");
        return std::nullopt;
    }
    return seed;
}

// A maybe's decision, drawn at `<scope>/maybe_<n>/decide`.
bool Validator::maybeDecision(const JsObject& node, const JsText& maybeKey) {
    JsValue p = substitute(cloneJson(node.value(u"probability")));
    if (containsRandom(p)) p = resolveRandomAt(p, draws::joinKey({maybeKey, u"p"}));
    const double probability = p.toObject().value(kValueKey).toDouble(-1);
    if (nodeType(p) != NodeKind::Number || !(probability >= 0 && probability <= 1)) {
        if (isTruthy(p)) {
            pushDiag(u"S012", node, u"maybe(p): the probability must be a number between 0 and 1");
        }
        return false;
    }
    draws_ = true;
    return draws::chanceFrom(draws::drawU32(scopeSeed(), scopedKey({maybeKey, u"decide"})), probability);
}

void Validator::recordDecision(const char16_t* kind, const JsText& key, const JsValue& outcome) {
    compileDecisions_.append(JsArray{kind, key, outcome});
}

// ---------------------------------------------------------------- parts

// The part a `use` names: by name, or drawn by pick() at the use's key. Every
// candidate of a pick is checked against the use's arguments.
std::optional<JsObject> Validator::resolvePartTarget(const JsObject& use, const JsText& useKey) {
    const auto lookUp = [&](const JsText& name) -> std::optional<JsObject> {
        const auto found = partDecls_.find(name);
        if (found == partDecls_.end()) {
            pushDiag(u"S012", use,
                     JsText(u"No part named '%1'. Parts: %2")
                         .arg(name, partNames_.isEmpty() ? JsText(u"none") : partNames_.join(JsString(u", "))));
            return std::nullopt;
        }
        if (found->second.value(u"planIndex").toDouble() > statementIndex_) {
            pushDiag(u"S012", use, JsText(u"part '%1' is used before it is declared").arg(name));
            return std::nullopt;
        }
        std::set<JsText> lets;
        for (const JsValue& item : found->second.value(u"body").toArray()) {
            if (nodeType(item) == NodeKind::VarAssign) lets.insert(item.toObject().value(kNameKey).toString());
        }
        for (const JsText& argument : kwargsOf(use).keys()) {
            if (!argument.startsWith(u"_") && !lets.contains(argument)) {
                pushDiag(u"S012", use, JsText(u"part '%1' has no let '%2'").arg(name, argument));
            }
        }
        return found->second;
    };
    JsValue target = use.value(u"target");
    if (nodeType(target) == NodeKind::Random) {
        const JsObject call = target.toObject();
        if (call.value(u"fn").toString() != JsText(u"pick")) {
            pushDiag(u"S012", use, u"use() takes a part name, or pick() of part names");
            return std::nullopt;
        }
        for (const JsValue& argument : call.value(kArgsKey).toArray()) {
            if (nodeType(argument) != NodeKind::Ident) {
                pushDiag(u"S012", use, u"use(pick(...)) takes part names");
                return std::nullopt;
            }
            lookUp(argument.toObject().value(kNameKey).toString());
        }
        target = resolveRandomAt(target, draws::joinKey({useKey, u"part"}));
    }
    if (nodeType(target) != NodeKind::Ident) {
        if (isTruthy(target)) pushDiag(u"S012", use, u"use() takes a part name, or pick() of part names");
        return std::nullopt;
    }
    const JsText name = target.toObject().value(kNameKey).toString();
    const std::optional<JsObject> decl = lookUp(name);
    if (decl && partStack_.contains(name)) {
        JsList path = partStack_;
        path.append(name);
        pushDiag(u"S012", use, JsText(u"part nesting is circular: %1").arg(path.join(JsString(u" -> "))));
        return std::nullopt;
    }
    return decl;
}

// The part instance being compiled, or null.
JsValue Validator::partUseKey() const {
    if (partUseIds_.empty()) return JsValue(JsValue::Null);
    JsText key;
    for (const int id : partUseIds_) {
        if (!key.isEmpty()) key += u'/';
        key += js::numberToString(id);
    }
    return key;
}

// Run `body` inside a use of `decl`: the use's arguments evaluated where the
// use is written, the part's lets declared, and the key scope, seed scope and
// occurrence names of the part body in place.
void Validator::withPart(const JsObject& decl, const JsObject& use, const JsText& useKey,
                         const PartBody& body) {
    const JsText partName = decl.value(kNameKey).toString();
    const JsObject useKwargs = kwargsOf(use);
    const std::optional<double> seed = ownSeed(useKwargs, use, false);
    struct Override {
        JsValue value;
        std::optional<int> binding;
    };
    std::map<JsText, Override> overrides;
    const JsValue outerUseKey = partUseKey();
    const LetScope outerScope = symbolLets_;
    for (const JsText& name : useKwargs.keys()) {
        if (name.startsWith(u"_")) continue;
        const JsValue written = useKwargs.value(name);
        Override override{substitute(cloneJson(written)), std::nullopt};
        if (containsRandom(override.value)) {
            JsValue drawn = override.value;
            override.value = resolveRandomAt(drawn, draws::joinKey({useKey, u"arg:" + name}));
            if (override.value.isUndefined()) continue;
            override.binding = static_cast<int>(letBindings_.size());
            letBindings_.push_back({JsValue(JsValue::Null), written, drawn, outerUseKey, outerScope});
        } else if (nodeType(written) == NodeKind::Ident) {
            const auto outer = outerScope.find(written.toObject().value(kNameKey).toString());
            if (outer != outerScope.end()) override.binding = outer->second;
        }
        if (!override.value.isUndefined()) overrides.insert_or_assign(name, std::move(override));
    }

    const JsList savedScope = keyScope_;
    if (seed) {
        keyScope_ = {JsText(u"part:" + partName)};
        seedScopes_.push_back({*seed, true});
    } else {
        keyScope_.append(useKey);
    }
    partScopes_.append(keyScope_.join(u'/'));
    const auto savedCounts = std::exchange(occurrenceCounts_, {});
    // Each instance of the part counts its lets' declarations afresh, so two
    // uses under one `_seed:` draw alike.
    const auto savedLets = std::exchange(letDeclarations_, {});
    // A part body is its own naming body: its `if` statements are numbered
    // from 1 in each instance.
    const int savedIfCount = std::exchange(ifCount_, 0);
    const JsArray items = JsValue(applyNodeEdits(decl.value(u"body").raw())).toArray();
    NamingBody naming;
    collectAuthoredIds(items, naming.authored);
    const NamingBody savedNaming = std::exchange(namingBody_, std::move(naming));
    usePath_.push_back({useKey.mid(std::ssize(JsString(u"use@"))), useKwargs.contains(kIdKey)});
    const auto savedSymbols = symbols_;
    const LetScope savedSymbolLets = symbolLets_;
    partUseIds_.push_back(++partUseCounter_);
    partStack_.append(partName);

    body(items, [&](const JsObject& item) {
        // A part's top-level let, replaced by a use argument or not. A
        // replaced let is still validated and drawn; its value is not used.
        // The argument takes the let's place, so its elements, at any depth,
        // come from a let.
        declareVar(item);
        const JsText name = item.value(kNameKey).toString();
        const auto found = overrides.find(name);
        if (found == overrides.end()) return;
        recordLetCalls(useKwargs.value(name));
        // A copy for each declaration it replaces, so each marks its own. The
        // argument's ids are written in it, as a let's are, and every use
        // shares them. Its elements draw under the replaced let's key, named
        // by their place in the argument: they are not counted in the body.
        JsValue value = cloneSymbol(found->second.value);
        if (nodeType(value) == NodeKind::Chain || nodeType(value) == NodeKind::Call) {
            const size_t declaration = objectIdentity(item).value_or(0);
            // A let that held no effect gets a key of its own here.
            if (!letKeys_.contains(declaration)) {
                letKeys_[declaration] = {letKeyOf(name, u"effect"), keyScope_.join(u'/'), partScope()};
            }
            value = nameLetArgument(value, letKeys_.at(declaration));
        }
        symbols_.insert(name, value);
        setSymbolLet(name, found->second.binding);
    });

    partStack_.pop_back();
    partUseIds_.pop_back();
    for (const JsValue& itemVal : items) {
        if (nodeType(itemVal) != NodeKind::VarAssign) continue;
        const JsText name = itemVal.toObject().value(kNameKey).toString();
        if (savedSymbols.contains(name)) symbols_.insert(name, savedSymbols.value(name));
        else symbols_.erase(name);
        const auto previous = savedSymbolLets.find(name);
        setSymbolLet(name, previous == savedSymbolLets.end() ? std::nullopt : std::optional<int>(previous->second));
    }
    occurrenceCounts_ = savedCounts;
    partScopes_.pop_back();
    letDeclarations_ = savedLets;
    ifCount_ = savedIfCount;
    namingBody_ = savedNaming;
    usePath_.pop_back();
    if (seed) seedScopes_.pop_back();
    keyScope_ = savedScope;
}

// A use's key name: its `_id:`, checked as an element's, or its occurrence
// name.
JsText Validator::useKeyName(const JsObject& use) {
    JsValue idNode = kwargsOf(use).value(kIdKey);
    if (!idNode.isUndefined()
        && (nodeType(idNode) != NodeKind::String
            || !isValidElementIdentity(idNode.toObject().value(kValueKey).toString()))) {
        pushDiag(u"S001", isTruthy(idNode.toObject().value(kLocKey)) ? idNode : JsValue(use),
                 u"_id: takes a string literal of letters, digits and '_' that starts with a letter");
        idNode = JsValue(JsValue::Undefined);
    }
    return keyNameFor(nextOccurrence(u"use"), idNode, use);
}

// Validation owns these IDs. Value copies retain hidden fields; deliberate
// JSON clones discard them, just as a reference clone has a new identity.
Value assignNodeIdentities(const Value& value, size_t& last) {
    if (value.is_array()) {
        Array out;
        for (const Value& item : value.as_array()) out.push_back(assignNodeIdentities(item, last));
        return Value(std::move(out));
    }
    if (!value.is_object()) return value;
    Object out;
    for (const JsString& key : value.as_object().keys())
        out.set(key, assignNodeIdentities(*value.as_object().find(key), last));
    for (const JsString& key : value.as_object().hidden_keys())
        if (key != nodeIdentityKey) out.define_hidden(key, *value.as_object().find(key));
    if (last >= 9007199254740991ULL) throw std::length_error("AST node count exceeds the exact identity range");
    out.define_hidden(nodeIdentityKey, Value(static_cast<double>(++last)));
    return Value(std::move(out));
}
// The same for the nodes that have none: an element the compiler rebuilt.
Value completeNodeIdentities(const Value& value, size_t& last) {
    if (value.is_array()) {
        Array out;
        for (const Value& item : value.as_array()) out.push_back(completeNodeIdentities(item, last));
        return Value(std::move(out));
    }
    if (!value.is_object()) return value;
    Object out = value.as_object();
    for (const JsString& key : out.keys()) out.set(key, completeNodeIdentities(*out.find(key), last));
    if (!out.find(nodeIdentityKey)) out.define_hidden(nodeIdentityKey, Value(static_cast<double>(++last)));
    return Value(std::move(out));
}
std::optional<size_t> objectIdentity(const JsValue& node) { return nodeIdentity(node.raw()); }

// ---------------------------------------------------------------- element names

// The op a call names, as the compiler resolves it, or empty.
JsText Validator::opNameOf(const JsObject& call) const {
    const JsText name = call.value(kNameKey).toString();
    const JsValue ns = call.value(kNamespaceKey);
    JsList candidates;
    if (ns.isObject() && isTruthy(ns.toObject().value(u"resolved"))) {
        candidates.append(ns.toObject().value(u"resolved").toString() + u'.' + name);
    }
    if (ns.isObject()) {
        for (const JsValue& v : ns.toObject().value(u"searchOrder").toArray()) {
            candidates.append(v.toString() + u'.' + name);
        }
    } else {
        for (const JsText& v : programSearchOrder_) candidates.append(v + u'.' + name);
    }
    for (const JsText& candidate : candidates) {
        if (reg_.getOp(candidate)) return candidate;
    }
    return JsText();
}

// The recorded op a call's `_drawOp:` names, or empty.
JsText Validator::validDrawOrigin(const JsObject& call, const JsText& op) {
    const JsValue node = kwargsOf(call).value(kDrawOpKey);
    if (nodeType(node) != NodeKind::String || node.toObject().contains(kVarRefKey)
        || !node.toObject().value(kValueKey).isString()) {
        return JsText();
    }
    const JsText origin = decodeJsonStringLiteralContent(node.toObject().value(kValueKey).toString());
    return isValidDrawOrigin(origin, op) ? origin : JsText();
}

// The name an element's occurrence is counted under: its op's first name, or
// the name as written when no migration entry renames its op.
JsText Validator::occurrenceOf(const JsObject& call) const {
    const JsText op = opNameOf(call);
    if (!op.isEmpty()) {
        const JsText origin = validDrawOrigin(call, op);
        const JsText first = drawKeyEffectName(origin.isEmpty() ? op : origin);
        if (first != op) return first.split(u'.', false).back();
    }
    return call.value(kNameKey).toString();
}

JsText Validator::nextOccurrence(const JsText& effectName) {
    return effectName + u'_' + js::numberToString(++occurrenceCounts_[effectName]);
}

// An element's key name: its `_id:` if this is the first element of the naming
// body to claim it, otherwise its occurrence name, with `'` added while that
// name is an authored id or already given.
JsText Validator::keyNameFor(const JsText& occurrence, const JsValue& idNode, const JsValue& at) {
    if (nodeType(idNode) == NodeKind::String) {
        const JsText id = idNode.toObject().value(kValueKey).toString();
        if (isValidElementIdentity(id) && namingBody_.claimed.insert(id).second) return id;
    }
    JsText name = occurrence;
    while (namingBody_.authored.contains(name) || namingBody_.given.contains(name)) name = name + u'\'';
    namingBody_.given.insert(name);
    if (name != occurrence) {
        pushDiag(JsText(u"S014"), at,
                 JsText(u"'%1' is another element's _id:, so this element draws as '%2'").arg(occurrence, name));
    }
    return name;
}

// The key name of an element of a let's chain: the name the let gave it, which
// every use shares; or an `_id:` written where the let is called, if no
// earlier element claimed it.
JsText Validator::letKeyName(const JsObject& call, const JsValue& idNode, const JsValue& at) {
    const JsText own = call.value(kLetName).toString();
    if (nodeType(idNode) != NodeKind::String) return own;
    const JsObject node = idNode.toObject();
    const JsText id = node.value(kValueKey).toString();
    if (node.contains(kVarRefKey) || !isValidElementIdentity(id) || hasMark(node, kLetIdOrigin)
        || !namingBody_.claimed.insert(id).second) {
        return own;
    }
    const std::set<JsText>& names =
        letNames_[draws::joinKey({call.value(kLetScope).toString(), call.value(kLetKey).toString()})];
    JsText name = id;
    while (names.contains(name)) name = name + u'\'';
    if (name != id) {
        reportLetName(at, name,
                      JsText(u"'%1' is the let's own name for an element, so this element draws as '%2'").arg(id, name));
    }
    return name;
}

// A let's key segment: `let:<name>`, and `#<k>` from its second declaration in
// one scope. Lets that hold effects and lets that hold random values are
// counted apart, so neither moves the other's keys.
JsText Validator::letKeyOf(const JsText& name, const char16_t* kind) {
    const int declaration = ++letDeclarations_[keyScope_.join(u'/') + u'|' + name + u'|' + kind];
    const JsText key = JsText(u"let:") + name;
    return declaration == 1 ? key : JsText(key + u'#' + js::numberToString(declaration));
}

// Report S014 for a let's name once for each place, however many part
// instances compile it.
void Validator::reportLetName(const JsValue& at, const JsText& name, const JsText& message) {
    const JsText position = sourcePosition(at);
    if (!position.isEmpty() && !reportedLetNames_.insert(position + u'|' + name).second) return;
    pushDiag(JsText(u"S014"), at, message);
}

void Validator::collectAuthoredIds(const JsValue& nodeVal, std::set<JsText>& ids) {
    if (nodeVal.isArray()) {
        for (const JsValue& item : nodeVal.toArray()) collectAuthoredIds(item, ids);
        return;
    }
    if (!nodeVal.isObject() || nodeType(nodeVal) == NodeKind::PartDecl) return;
    const JsObject node = nodeVal.toObject();
    const JsValue idNode = node.value(kIdKey);
    if (nodeType(idNode) == NodeKind::String) {
        const JsText id = idNode.toObject().value(kValueKey).toString();
        if (isValidElementIdentity(id)) ids.insert(id);
    }
    for (const JsText& key : node.keys()) collectAuthoredIds(node.value(key), ids);
}

void Validator::recordLetCalls(const JsValue& nodeVal) {
    if (nodeVal.isArray()) {
        for (const JsValue& item : nodeVal.toArray()) recordLetCalls(item);
        return;
    }
    if (!nodeVal.isObject()) return;
    const JsObject node = nodeVal.toObject();
    if (nodeType(nodeVal) == NodeKind::Call) {
        const JsText position = sourcePosition(nodeVal);
        if (!position.isEmpty()) letCallPositions_.insert(position);
    }
    for (const JsText& key : node.keys()) recordLetCalls(node.value(key));
}

// The call an effect value starts with.
JsValue valueHead(const JsValue& value) {
    if (nodeType(value) != NodeKind::Chain) return value;
    const JsArray chain = value.toObject().value(u"chain").toArray();
    return chain.isEmpty() ? JsValue(JsValue::Undefined) : chain.first();
}

// Whether a value is written in a let.
bool Validator::writtenInLet(const JsValue& value) const {
    const JsValue head = valueHead(value);
    return head.isObject()
        && (hasMark(head.toObject(), kHeldByLet) || letCallPositions_.contains(sourcePosition(head)));
}

bool Validator::isEffectValue(const JsValue& node) {
    const JsText type = nodeType(node);
    if (type != NodeKind::Chain && type != NodeKind::Call) return false;
    if (!callToSurface(node).isUndefined()) return false;
    const JsValue head = valueHead(node);
    return nodeType(head) == NodeKind::Call && isTruthy(head.toObject().value(kNameKey));
}

// Count the effects and chains bound to a call's surface parameters: the
// compiler builds them as elements of their own.
JsObject Validator::markEffectValues(JsObject call) {
    const JsText opName = opNameOf(call);
    const OpSpec* spec = opName.isEmpty() ? nullptr : reg_.getOp(opName);
    if (!spec) return call;
    JsArray positionals = call.value(kArgsKey).toArray();
    JsObject kwargs = kwargsOf(call);
    // Each parameter's keyword as written, which may be a deprecated alias.
    std::map<JsText, JsText> written;
    for (const JsText& key : kwargs.keys()) {
        JsObject single;
        single.insert(key, kwargs.value(key));
        reg_.resolveParamAliases(opName, single);
        const JsText name = single.keys().first();
        if (name == key || !kwargs.contains(name)) written[name] = key;
    }
    JsObject bound;
    for (const auto& [name, key] : written) bound.insert(name, kwargs.value(key));
    const bool hasKwargs = call.value(kKwargsKey).isObject();
    for (const Binding& binding : bindArguments(call, spec->args, hasKwargs ? &bound : nullptr).bound) {
        if (binding.def->type != JsText(u"surface") || !isEffectValue(binding.node)) continue;
        if (binding.position >= 0) positionals[binding.position] = markLetValue(binding.node);
        else kwargs.insert(written.at(binding.def->name), markLetValue(binding.node));
    }
    call.insert(kArgsKey, positionals);
    if (hasKwargs) call.insert(kKwargsKey, kwargs);
    return call;
}

// Whether a call continues an element that a migration split: the element it
// was split from stands earlier in the chain.
bool isSplitContinuationOf(const JsText& origin, const JsText& op, const std::set<JsText>& splitOrigins) {
    return !origin.isEmpty() && !isMergeOrRenameOrigin(origin, op) && isValidSplitOrigin(origin, op)
        && splitOrigins.contains(origin);
}

// Count and mark the elements written in a let, in source order, on its
// substituted expression: the calls of its chain, keyed by the let, and the
// effects passed as values to them, at any depth. An element that already
// carries a mark comes from another let, where it was counted. The marks
// survive cloneSymbol, so every use of the let carries them.
JsValue Validator::markLetElements(const JsValue& nodeVal, const LetMarks& marks) {
    const bool isChain = nodeType(nodeVal) == NodeKind::Chain;
    JsArray calls = isChain ? nodeVal.toObject().value(u"chain").toArray() : JsArray{nodeVal};
    std::vector<size_t> own;
    std::set<JsText> splitOrigins;
    const auto mark = [&marks](JsObject& call) {
        call.define_hidden(kLetKey, marks.key);
        call.define_hidden(kLetScope, marks.scope);
        call.define_hidden(kLetBody, marks.body);
    };
    for (size_t i = 0; i < calls.size(); ++i) {
        if (nodeType(calls[i]) != NodeKind::Call || !isTruthy(calls[i].toObject().value(kNameKey))) continue;
        JsObject call = calls[i].toObject();
        const JsText op = opNameOf(call);
        const JsText origin = op.isEmpty() ? JsText() : validDrawOrigin(call, op);
        const bool mergeOrigin = !origin.isEmpty() && isMergeOrRenameOrigin(origin, op);
        if (!hasMark(call, kLetKey)) {
            mark(call);
            if (!isSplitContinuationOf(origin, op, splitOrigins)) {
                call.define_hidden(kLetOccurrence, nextOccurrence(occurrenceOf(call)));
                own.push_back(i);
                if (mergeOrigin) splitOrigins.insert(origin);
            }
        } else if (hasMark(call, kLetCallName)) {
            // A call of another let's name is this let's element, counted at
            // the other let.
            mark(call);
            call.define_hidden(kLetName, JsValue(JsValue::Undefined));
            own.push_back(i);
            if (mergeOrigin) splitOrigins.insert(origin);
        }
        calls[i] = markEffectValues(std::move(call));
    }
    nameLetElements(calls, own, marks);
    if (!isChain) return calls.first();
    JsObject out = nodeVal.toObject();
    out.insert(JsText(u"chain"), calls);
    return out;
}

// Name each element of a let's chain within the let, or of a use argument that
// replaces the let, as a program names its elements: an `_id:` written in the
// let, unless an earlier element of the let took it, else its occurrence name,
// with `'` added while that name is taken.
void Validator::nameLetElements(JsArray& calls, const std::vector<size_t>& own, const LetMarks& marks) {
    std::set<JsText> names;
    for (const size_t i : own) {
        JsObject call = calls[i].toObject();
        const JsValue idNode = kwargsOf(call).value(kIdKey);
        if (nodeType(idNode) != NodeKind::String || idNode.toObject().contains(kVarRefKey)) continue;
        const JsText id = idNode.toObject().value(kValueKey).toString();
        if (!isValidElementIdentity(id) || !names.insert(id).second) continue;
        call.define_hidden(kLetName, id);
        calls[i] = call;
    }
    for (const size_t i : own) {
        JsObject call = calls[i].toObject();
        if (hasMark(call, kLetName)) continue;
        const JsText occurrence = call.value(kLetOccurrence).toString();
        JsText name = occurrence;
        while (names.contains(name)) name = name + u'\'';
        if (name != occurrence) {
            reportLetName(call, name,
                          JsText(u"'%1' is another element's _id: in this let, so this element draws as '%2'")
                              .arg(occurrence, name));
        }
        call.define_hidden(kLetName, name);
        names.insert(name);
        calls[i] = call;
    }
    letNames_[draws::joinKey({marks.scope, marks.key})] = std::move(names);
}

// Mark the elements of a use argument that replaces a part's let. They draw
// under the let's key, named by their place in the argument.
JsValue Validator::nameLetArgument(const JsValue& nodeVal, const LetMarks& marks) {
    const bool isChain = nodeType(nodeVal) == NodeKind::Chain;
    JsArray calls = isChain ? nodeVal.toObject().value(u"chain").toArray() : JsArray{nodeVal};
    std::map<JsText, int> counts;
    std::vector<size_t> own;
    for (size_t i = 0; i < calls.size(); ++i) {
        if (nodeType(calls[i]) != NodeKind::Call || !isTruthy(calls[i].toObject().value(kNameKey))) continue;
        JsObject call = calls[i].toObject();
        if (hasMark(call, kLetKey)) continue;
        const JsText name = call.value(kNameKey).toString();
        call.define_hidden(kLetKey, marks.key);
        call.define_hidden(kLetScope, marks.scope);
        call.define_hidden(kLetBody, marks.body);
        call.define_hidden(kLetOccurrence, JsText(name + u'_' + js::numberToString(++counts[name])));
        JsObject kwargs = kwargsOf(call);
        const JsValue idNode = kwargs.value(kIdKey);
        if (idNode.isObject() && !hasMark(idNode.toObject(), kLetIdOrigin)) {
            JsObject marked = idNode.toObject();
            marked.define_hidden(kLetIdOrigin, ++letIdOrigins_);
            kwargs.insert(kIdKey, marked);
            call.insert(kKwargsKey, kwargs);
        }
        calls[i] = call;
        own.push_back(i);
    }
    nameLetElements(calls, own, marks);
    if (!isChain) return calls.first();
    JsObject out = nodeVal.toObject();
    out.insert(JsText(u"chain"), calls);
    return out;
}

// Count the elements of an effect passed as a value inside a let.
JsValue Validator::markLetValue(const JsValue& nodeVal) {
    const bool isChain = nodeType(nodeVal) == NodeKind::Chain;
    JsArray calls = isChain ? nodeVal.toObject().value(u"chain").toArray() : JsArray{nodeVal};
    std::set<JsText> splitOrigins;
    for (JsValue& callVal : calls) {
        if (nodeType(callVal) != NodeKind::Call || !isTruthy(callVal.toObject().value(kNameKey))) continue;
        JsObject call = callVal.toObject();
        if (!hasMark(call, kLetCounted) && !hasMark(call, kLetKey)) {
            call.define_hidden(kLetCounted, true);
            const JsText op = opNameOf(call);
            const JsText origin = op.isEmpty() ? JsText() : validDrawOrigin(call, op);
            if (!isSplitContinuationOf(origin, op, splitOrigins)) {
                nextOccurrence(occurrenceOf(call));
                if (!origin.isEmpty() && isMergeOrRenameOrigin(origin, op)) splitOrigins.insert(origin);
            }
        }
        callVal = markEffectValues(std::move(call));
    }
    if (!isChain) return calls.first();
    JsObject out = nodeVal.toObject();
    out.insert(JsText(u"chain"), calls);
    return out;
}

// Number each `_id:` written in a `let` value, once, so that every use of the
// value carries the same origin through cloneSymbol.
JsValue Validator::markLetIds(const JsValue& nodeVal) {
    if (nodeVal.isArray()) {
        JsArray out;
        for (const JsValue& item : nodeVal.toArray()) out.append(markLetIds(item));
        return out;
    }
    if (!nodeVal.isObject()) return nodeVal;
    JsObject node = nodeVal.toObject();
    const JsValue idNode = node.value(kIdKey);
    if (idNode.isObject() && !hasMark(idNode.toObject(), kLetIdOrigin)) {
        JsObject marked = idNode.toObject();
        marked.define_hidden(kLetIdOrigin, ++letIdOrigins_);
        node.insert(kIdKey, marked);
    }
    for (const JsText& key : node.keys()) node.insert(key, markLetIds(node.value(key)));
    return node;
}

// The names of a use path.
JsText usePathScope(const std::vector<JsText>& names) {
    JsText out;
    for (const JsText& name : names) {
        if (!out.isEmpty()) out += u'/';
        out += name;
    }
    return out;
}

// Check an element's `_id:` and copy it into its step's args. `record` is set
// when the id takes part in the duplicate check.
void Validator::resolveElementId(const JsValue& idNode, const JsValue& element, JsObject& args,
                                 std::optional<ElementIdRecord>& record) {
    if (idNode.isUndefined()) return;
    const JsObject node = idNode.toObject();
    const JsValue at = isTruthy(node.value(kLocKey)) ? idNode : element;
    const JsText id = node.value(kValueKey).toString();
    if (nodeType(idNode) != NodeKind::String || node.contains(kVarRefKey) || !isValidElementIdentity(id)) {
        pushDiag(JsText(u"S001"), at,
                 JsText(u"_id: takes a string literal of letters, digits and '_' that starts with a letter"));
        return;
    }
    args.insert(kIdKey, id);
    if (hasMark(node, kLetIdOrigin) && !letIdUses_.insert(node.value(kLetIdOrigin).toInt()).second) {
        pushDiag(JsText(u"S011"), at,
                 JsText(u"_id: \"%1\" is in a 'let' value used more than once, so its uses would share one id").arg(id));
        return;
    }
    std::vector<JsText> names;
    for (const UseName& use : usePath_) names.push_back(use.name);
    record = ElementIdRecord{id, at, usePathScope(names)};
}

// A read() or read3d() passed as a parameter value is a surface, not a chain
// element, so it takes no `_id:`.
void Validator::rejectValueId(const JsValue& node) {
    if (nodeType(node) != NodeKind::Read && nodeType(node) != NodeKind::Read3D) return;
    const JsValue idNode = node.toObject().value(kIdKey);
    if (idNode.isUndefined()) return;
    pushDiag(JsText(u"S001"), isTruthy(idNode.toObject().value(kLocKey)) ? idNode : node,
             JsText(u"_id: names a chain element, and a 'read()' or 'read3d()' passed as a value is not one"));
}

// The first element in step order keeps a duplicate `_id:`. Each later one
// gets S010 and `idDuplicate`, so it keeps its position key. A step in a part
// body carries its use path, because its id names it within that use only.
JsArray Validator::settleElementIds(const JsArray& plans) {
    if (elementIdRecords_.empty()) return plans;
    using Key = std::pair<JsText, JsText>;
    std::vector<Key> order;
    std::map<Key, std::vector<int>> stepsById;
    std::map<int, JsText> scopes;
    const JsList nested = {JsText(u"then"), JsText(u"elif"), JsText(u"else"), JsText(u"body")};
    auto collect = [&](auto& self, const JsValue& nodeVal) -> void {
        if (nodeVal.isArray()) {
            for (const JsValue& item : nodeVal.toArray()) self(self, item);
            return;
        }
        if (!nodeVal.isObject()) return;
        const JsObject node = nodeVal.toObject();
        for (const JsValue& step : node.value(u"chain").toArray()) {
            const JsValue temp = step.toObject().value(u"temp");
            const auto record = temp.isDouble() ? elementIdRecords_.find(temp.toInt()) : elementIdRecords_.end();
            if (record == elementIdRecords_.end()) continue;
            if (!record->second.scope.isEmpty()) scopes[record->first] = record->second.scope;
            const Key key{record->second.scope, record->second.id};
            std::vector<int>& steps = stepsById[key];
            if (steps.empty()) order.push_back(key);
            steps.push_back(record->first);
        }
        for (const JsText& key : nested) self(self, node.value(key));
    };
    collect(collect, plans);

    std::set<int> duplicates;
    for (const Key& key : order) {
        std::vector<int>& steps = stepsById[key];
        std::sort(steps.begin(), steps.end());
        for (size_t i = 1; i < steps.size(); ++i) {
            duplicates.insert(steps[i]);
            pushDiag(JsText(u"S010"), elementIdRecords_.at(steps[i]).at,
                     JsText(u"Duplicate _id: \"%1\": another element, compiled before this one, keeps it").arg(key.second));
        }
    }
    if (duplicates.empty() && scopes.empty()) return plans;

    auto settle = [&](auto& self, const JsValue& nodeVal) -> JsValue {
        if (nodeVal.isArray()) {
            JsArray out;
            for (const JsValue& item : nodeVal.toArray()) out.append(self(self, item));
            return out;
        }
        if (!nodeVal.isObject()) return nodeVal;
        JsObject node = nodeVal.toObject();
        if (node.value(u"chain").isArray()) {
            JsArray chain;
            for (const JsValue& stepVal : node.value(u"chain").toArray()) {
                JsObject step = stepVal.toObject();
                const JsValue temp = step.value(u"temp");
                if (temp.isDouble()) {
                    const auto scope = scopes.find(temp.toInt());
                    if (scope != scopes.end()) step.insert(JsText(u"idScope"), scope->second);
                    if (duplicates.contains(temp.toInt())) step.insert(JsText(u"idDuplicate"), true);
                }
                chain.append(step);
            }
            node.insert(JsText(u"chain"), chain);
        }
        for (const JsText& key : nested) {
            if (node.contains(key)) node.insert(key, self(self, node.value(key)));
        }
        return node;
    };
    return settle(settle, plans).toArray();
}

// Whether an effect call, or a chain of them, has a random call among its
// arguments.
bool callsHaveRandom(const JsValue& nodeVal) {
    const JsText type = nodeType(nodeVal);
    if (type == NodeKind::Chain) {
        const JsArray chain = nodeVal.toObject().value(u"chain").toArray();
        return std::any_of(chain.begin(), chain.end(), callsHaveRandom);
    }
    if (type != NodeKind::Call) return false;
    const auto drawn = [](const JsValue& argument) { return containsRandom(argument) || callsHaveRandom(argument); };
    const JsObject node = nodeVal.toObject();
    const JsArray args = node.value(kArgsKey).toArray();
    if (std::any_of(args.begin(), args.end(), drawn)) return true;
    const JsObject kwargs = kwargsOf(node);
    const JsList keys = kwargs.keys();
    return std::any_of(keys.begin(), keys.end(), [&](const JsText& key) { return drawn(kwargs.value(key)); });
}

void Validator::setSymbolLet(const JsText& name, std::optional<int> binding) {
    if (binding) symbolLets_.insert_or_assign(name, *binding);
    else symbolLets_.erase(name);
}

// Whether a value reads the name of a random `let`.
bool Validator::readsRandomLet(const JsValue& nodeVal) const {
    if (symbolLets_.empty()) return false;
    if (nodeVal.isArray()) {
        const JsArray items = nodeVal.toArray();
        return std::any_of(items.begin(), items.end(), [this](const JsValue& item) { return readsRandomLet(item); });
    }
    if (!nodeVal.isObject()) return false;
    const JsObject node = nodeVal.toObject();
    if (nodeType(nodeVal) == NodeKind::Ident && symbolLets_.contains(node.value(kNameKey).toString())) return true;
    const JsList keys = node.keys();
    return std::any_of(keys.begin(), keys.end(), [&](const JsText& key) {
        return key != kLocKey && readsRandomLet(node.value(key));
    });
}

void Validator::declareVar(const JsObject& v) {
    const JsText name = v.value(kNameKey).toString();
    const size_t declaration = objectIdentity(v).value_or(0);
    const JsValue written = v.value(u"expr");
    letKeys_.erase(declaration);
    recordLetCalls(written);
    const LetScope outerScope = symbolLets_;
    std::optional<int> binding;
    JsValue expr = substitute(cloneJson(written), {name});
    const JsText heldType = nodeType(expr);
    const bool vector = heldType == NodeKind::Call && isVectorName(expr.toObject().value(kNameKey).toString());
    if ((heldType == NodeKind::Chain || heldType == NodeKind::Call) && !vector) {
        if (callsHaveRandom(expr)) {
            pushDiag(JsText(u"S013"), v,
                     JsText(u"Random calls in an effect held by a let are not supported yet: '%1'").arg(name));
        }
        // The elements written in a let are counted here, once, and not where
        // the let is used. The key carries the scope the let is written in, so
        // every use of the let in its body draws alike, wherever it is.
        const LetMarks marks{letKeyOf(name, u"effect"), keyScope_.join(u'/'), partScope()};
        letKeys_[declaration] = marks;
        expr = markLetElements(expr, marks);
    } else if (containsRandom(expr)) {
        const JsValue resolved = resolveRandomAt(expr, letKeyOf(name, u"value"));
        if (resolved.isUndefined()) return;
        // The substituted source, with each call's draw, for pinning.
        letSources_.insert(js::numberToString(static_cast<double>(declaration)), expr);
        binding = static_cast<int>(letBindings_.size());
        letBindings_.push_back({static_cast<double>(declaration), written, expr, partUseKey(), outerScope});
        expr = resolved;
    } else if (nodeType(written) == NodeKind::Ident) {
        const auto outer = outerScope.find(written.toObject().value(kNameKey).toString());
        if (outer != outerScope.end()) binding = outer->second;
    }
    expr = markLetIds(expr);
    const JsText exprType = nodeType(expr);
    if (expr.isUndefined() || expr.isNull()
        || (exprType == NodeKind::Ident
            && (expr.toObject().value(kNameKey).toString() == JsText(u"null")
                || expr.toObject().value(kNameKey).toString() == JsText(u"undefined")))) {
        pushDiag(JsText(u"S004"), v);
        return;
    }
    if (exprType == NodeKind::Ident) {
        const JsText identName = expr.toObject().value(kNameKey).toString();
        if (!symbols_.contains(identName) && !stateValues().contains(identName) && reg_.getOp(identName) == nullptr
            && !canResolveOpName(identName)) {
            pushDiag(JsText(u"S003"), expr);
            return;
        }
    }
    JsValue symbol = expr;
    if (exprType == NodeKind::Chain && expr.toObject().value(u"chain").toArray().size() == 1) {
        symbol = expr.toObject().value(u"chain").toArray().first();
    } else if (exprType == NodeKind::Member) {
        const JsValue resolved = resolveEnum(normalizeMemberPath(expr.toObject().value(u"path")));
        if (resolved.isDouble()) symbol = Enums::leaf(resolved.toDouble());
        else if (!resolved.isUndefined()) symbol = resolved;
    }
    // Every call of the let's name shares the nodes of its value.
    symbols_.insert(name, completeNodeIdentities(symbol.raw(), lastIdentity_));
    setSymbolLet(name, binding);
}

// A statement that reads a variable before any let assigns it gets
// S003 "Variable used before assignment" at the identifier. Other
// diagnostics for that identifier node are not added.
void Validator::reportReadsBeforeLet(const JsValue& nodeVal) {
    if (pendingLets_.empty() || (!nodeVal.isObject() && !nodeVal.isArray())) return;
    if (nodeVal.isArray()) {
        for (const JsValue& item : nodeVal.toArray()) reportReadsBeforeLet(item);
        return;
    }
    const JsObject node = nodeVal.toObject();
    if (node.value(JsText(u"type")).toString() == NodeKind::Ident) {
        const JsText name = node.value(JsText(u"name")).toString();
        if (pendingLets_.contains(name) && !symbols_.contains(name)) {
            const auto identity = objectIdentity(nodeVal);
            if (identity && !readsBeforeLet_.contains(*identity)) {
                const JsValue position = node.value(JsText(u"position"));
                JsObject synthetic;
                synthetic.insert(JsText(u"type"), NodeKind::Ident);
                synthetic.insert(JsText(u"name"), name);
                if (position.isObject()) {
                    const JsObject pos = position.toObject();
                    JsObject loc;
                    loc.insert(JsText(u"line"), pos.value(JsText(u"line")));
                    loc.insert(JsText(u"column"), pos.value(JsText(u"column")));
                    synthetic.insert(JsText(u"loc"), loc.raw());
                }
                pushDiag(JsText(u"S003"), synthetic.raw());
                readsBeforeLet_.insert(*identity);
            }
            return;
        }
    }
    for (const JsText& key : node.keys()) reportReadsBeforeLet(node.value(key));
}

JsValue Validator::buildNamespaceSnapshot(const JsValue& callNamespaceVal) {
    if (!callNamespaceVal.isObject()) return JsValue(JsValue::Undefined);
    const JsObject cn = callNamespaceVal.toObject();
    JsObject callSnap;
    callSnap.insert(JsText(u"name"), cn.value(JsText(u"name")).isString()
                                                 ? cn.value(JsText(u"name"))
                                                 : JsValue(JsValue::Null));
    callSnap.insert(JsText(u"resolved"), cn.value(JsText(u"resolved")).isString()
                                                     ? cn.value(JsText(u"resolved"))
                                                     : JsValue(JsValue::Null));
    callSnap.insert(JsText(u"explicit"), isTruthy(cn.value(JsText(u"explicit"))));
    callSnap.insert(JsText(u"source"), cn.value(JsText(u"source")).isString()
                                                   ? cn.value(JsText(u"source"))
                                                   : JsValue(JsValue::Null));
    if (cn.value(JsText(u"searchOrder")).isArray()) {
        callSnap.insert(JsText(u"searchOrder"), cn.value(JsText(u"searchOrder")));
    }
    if (isTruthy(cn.value(JsText(u"fromOverride")))) {
        callSnap.insert(JsText(u"fromOverride"), true);
    }
    JsObject snapshot;
    snapshot.insert(JsText(u"call"), callSnap);
    if (isTruthy(cn.value(JsText(u"resolved")))) {
        snapshot.insert(JsText(u"resolved"), cn.value(JsText(u"resolved")));
    }
    return snapshot;
}

// ---------------------------------------------------------------- surfaces

JsValue Validator::toSurface(const JsValue& argVal) {
    if (!argVal.isObject()) return JsValue(JsValue::Undefined);
    const JsObject arg = argVal.toObject();
    const JsText t = arg.value(JsText(u"type")).toString();
    auto ref = [&](const char* kind) {
        JsObject o;
        o.insert(JsText(u"kind"), JsText::fromLatin1(kind));
        o.insert(JsText(u"name"), arg.value(JsText(u"name")));
        return JsValue(o);
    };
    if (t == NodeKind::OutputRef) return ref("output");
    if (t == NodeKind::SourceRef) return ref("source");
    if (t == NodeKind::XyzRef) return ref("xyz");
    if (t == NodeKind::VelRef) return ref("vel");
    if (t == NodeKind::RgbaRef) return ref("rgba");
    if (t == NodeKind::MeshRef) return ref("mesh");
    if (t == NodeKind::Ident && arg.value(JsText(u"name")).toString() == JsText(u"none")) {
        return ref("output");
    }
    if (t == NodeKind::Ident && stateSurfaces().contains(arg.value(JsText(u"name")).toString())) {
        return ref("state");
    }
    return JsValue(JsValue::Undefined);
}

JsValue Validator::callToSurface(const JsValue& nodeVal) {
    if (!nodeVal.isObject()) return JsValue(JsValue::Undefined);
    const JsObject node = nodeVal.toObject();
    if (node.value(JsText(u"type")).toString() == NodeKind::Chain
        && node.value(JsText(u"chain")).toArray().size() == 1) {
        return callToSurface(node.value(JsText(u"chain")).toArray().first());
    }
    if (node.value(JsText(u"type")).toString() != NodeKind::Call
        || !surfacePassthroughCalls().contains(node.value(JsText(u"name")).toString())) {
        return JsValue(JsValue::Undefined);
    }
    JsValue target;
    const JsArray args = node.value(JsText(u"args")).toArray();
    if (!args.isEmpty()) {
        target = args.first();
    } else if (node.value(JsText(u"kwargs")).isObject()) {
        target = node.value(JsText(u"kwargs")).toObject().value(JsText(u"tex"));
    }
    if (target.isUndefined() || target.isNull()) return JsValue(JsValue::Undefined);
    return toSurface(target);
}

JsText Validator::surfaceName(const JsValue& nVal) {
    if (!nVal.isObject()) return JsText();
    const JsObject n = nVal.toObject();
    return n.value(JsText(u"name")).toString();
}

JsValue Validator::make3dRef(const JsValue& nVal, const JsText& defaultKind) {
    const JsText name = surfaceName(nVal);
    if (name.isEmpty()) return JsValue(JsValue::Undefined);
    JsText kind = defaultKind;
    if (defaultKind == JsText(u"vol")) {
        kind = (nodeType(nVal) == NodeKind::VolRef) ? JsText(u"vol") : JsText(u"tex3d");
    } else {
        kind = JsText(u"geo");
    }
    JsObject o;
    o.insert(JsText(u"kind"), kind);
    o.insert(JsText(u"name"), name);
    return o;
}

// ---------------------------------------------------------------- control flow

// Reference evalExpr: substitute(clone(node)), S006 for a starter chain, and
// enum resolution of a Member (a number becomes a Number node; any other
// resolved value is returned as is).
JsValue Validator::evalExpr(const JsValue& node) {
    const JsValue expr = substitute(cloneJson(node));
    if (isStarterChain(expr)) {
        const JsValue head = firstChainCall(expr);
        if (!head.isUndefined()) pushDiag(JsText(u"S006"), head);
    }
    if (nodeType(expr) == NodeKind::Member) {
        const JsValue resolved = resolveEnum(normalizeMemberPath(expr.toObject().value(JsText(u"path"))));
        if (resolved.isDouble()) return JsValue(ast::number(resolved.toDouble()).native());
        if (!resolved.isUndefined()) return resolved;
    }
    return expr;
}

// Reference evalCondition. Function conditions retain an fn property in the
// raw Value; ordinary JSON serialization omits it.
JsValue Validator::evalCondition(const JsValue& node) {
    const JsValue expr = evalExpr(node);
    if (!isTruthy(expr)) return false;
    const JsText t = nodeType(expr);
    const JsObject o = expr.toObject();
    if (t == NodeKind::Number) {
        // evalExpr's clone is a JSON round trip, so NaN and Infinity read
        // back as null, and toBoolean(null) is false.
        const JsValue v = o.value(JsText(u"value"));
        if (v.isDouble()) return std::isfinite(v.toDouble()) && v.toDouble() != 0.0;
        return isTruthy(v);
    }
    if (t == NodeKind::Boolean) return isTruthy(o.value(JsText(u"value")));
    if (t == NodeKind::Func) {
        const JsText src = o.value(JsText(u"src")).toString();
        if (funcCompiles(src)) return JsObject{{JsText(u"fn"), Value::function(src)}};
        pushDiag(JsText(u"S001"), expr, JsText(u"Invalid function expression: '%1'").arg(funcSnippet(src)));
        return false;
    }
    if (t == NodeKind::Ident) {
        const JsText name = o.value(JsText(u"name")).toString();
        if (symbols_.contains(name)) return evalCondition(symbols_.value(name));
        if (stateValues().contains(name)) return JsObject{{JsText(u"fn"), Value::function(name)}};
        pushDiag(JsText(u"S003"), expr);
        return false;
    }
    if (t == NodeKind::Member) {
        const JsValue pathVal = o.value(JsText(u"path"));
        const JsValue cur = resolveEnum(normalizeMemberPath(pathVal));
        if (!cur.isUndefined()) return isTruthy(cur);
        JsList segs;
        for (const JsValue& s : pathVal.toArray()) segs.append(s.toString());
        const JsText pathText = segs.join(u'.');
        pushDiag(JsText(u"S001"), expr,
                 JsText(u"Unknown enum path: '%1'").arg(pathText.isEmpty() ? JsText(u"unknown") : pathText));
        return false;
    }
    return false;
}

JsArray Validator::compileBlock(const JsValue& body) {
    JsArray result;
    // A `let` inside a block applies to the rest of that block only, so a
    // block cannot change how statements outside it compile.
    struct Shadowed {
        JsText name;
        JsValue symbol;
        std::optional<int> binding;
    };
    std::vector<Shadowed> shadowed;
    std::set<JsText> shadowedNames;
    for (const JsValue& sVal : body.toArray()) {
        const JsObject s = sVal.toObject();
        if (nodeType(sVal) == NodeKind::VarAssign) {
            const JsText name = s.value(kNameKey).toString();
            if (shadowedNames.insert(name).second) {
                const auto binding = symbolLets_.find(name);
                shadowed.push_back({name, symbols_.value(name),
                                    binding == symbolLets_.end() ? std::nullopt : std::optional<int>(binding->second)});
            }
            declareVar(s);
            // Kept as the parser node, like the top-level `vars` entries
            result.append(sVal);
            continue;
        }
        const JsValue compiled = compileStmt(s);
        if (!compiled.isUndefined()) result.append(compiled);
    }
    for (const auto& [name, previous, binding] : shadowed) {
        if (!previous.isUndefined()) symbols_.insert(name, previous);
        else symbols_.erase(name);
        setSymbolLet(name, binding);
    }
    return result;
}

// ---------------------------------------------------------------- statement compilation

// Control-flow plans, and chains with a use or a maybe, keep their parser
// statement as a hidden `source`, so the unparser can write them as written.
// The public compiled plan shape is unchanged.
JsObject withSource(JsObject plan, const JsObject& stmt) {
    plan.define_hidden(JsText(u"source"), stmt.raw());
    return plan;
}

JsObject branchPlan(const JsValue& cond, const JsArray& body, const JsArray& elif = {}, const JsArray& otherwise = {}) {
    return JsObject{{kTypeKey, u"Branch"}, {u"cond", cond}, {u"then", body}, {u"elif", elif}, {u"else", otherwise}};
}

bool hasStructure(const JsArray& calls) {
    return std::any_of(calls.begin(), calls.end(), [](const JsValue& call) {
        return nodeType(call) == NodeKind::Use || nodeType(call) == NodeKind::MaybeTail;
    });
}

JsObject Validator::compileIf(const JsObject& stmt) {
    const JsText ifKey = JsText(u"if_") + js::numberToString(++ifCount_);
    const auto condition = [&](const JsValue& written, int branch) {
        reportReadsBeforeLet(written);
        if (!containsRandom(written)) return evalCondition(written);
        JsValue drawn = substitute(cloneJson(written));
        const JsValue resolved =
            resolveRandomAt(drawn, draws::joinKey({ifKey, u"cond" + js::numberToString(branch)}));
        return resolved.isUndefined() ? JsValue(false) : evalCondition(resolved);
    };
    const auto inBranch = [&](int branch, const JsValue& body) {
        keyScope_.append(ifKey + u"/b" + js::numberToString(branch));
        const JsArray compiled = compileBlock(body);
        keyScope_.pop_back();
        return compiled;
    };
    const auto outcome = [](const JsValue& cond) { return cond.isBool() ? cond : JsValue(u"dynamic"); };

    const JsValue cond = condition(stmt.value(u"condition"), 0);
    recordDecision(u"if", scopedKey({ifKey}), outcome(cond));
    const size_t entryIndex = compileDecisions_.size() - 1;
    JsArray entry = compileDecisions_.back().toArray();
    // The first branch that is always taken hides the ones after it.
    bool taken = cond.isBool() && cond.toBool();
    size_t kept = compileDecisions_.size();
    const JsArray thenBranch = inBranch(0, stmt.value(u"then"));
    if (cond.isBool() && !cond.toBool()) compileDecisions_.resize(kept);
    JsArray elif;
    int branch = 0;
    for (const JsValue& item : stmt.value(u"elif").toArray()) {
        ++branch;
        const JsValue itemCond = condition(item.toObject().value(u"condition"), branch);
        const bool reachable = !taken;
        if (reachable) {
            entry.append(outcome(itemCond));
            taken = itemCond.isBool() && itemCond.toBool();
        }
        kept = compileDecisions_.size();
        const JsArray body = inBranch(branch, item.toObject().value(u"then"));
        if (!reachable || (itemCond.isBool() && !itemCond.toBool())) compileDecisions_.resize(kept);
        elif.append(JsObject{{u"cond", itemCond}, {u"then", body}});
    }
    kept = compileDecisions_.size();
    const JsArray elseBranch = inBranch(branch + 1, stmt.value(u"else"));
    if (taken) compileDecisions_.resize(kept);
    compileDecisions_[entryIndex] = entry;
    return branchPlan(cond, thenBranch, elif, elseBranch);
}

// Drop the steps a `maybe` that was not taken compiled: their numbers are
// given again.
void Validator::rewindTemps(int temp) {
    tempIndex_ = temp;
    elementIdRecords_.erase(elementIdRecords_.lower_bound(temp), elementIdRecords_.end());
}

// Reference compileStmt. Nothing downstream executes Break, Continue or
// Return plans: the expander records an error for each and skips the plan.
JsValue Validator::compileStmt(const JsObject& stmt) {
    const JsText t = stmt.value(kTypeKey).toString();
    if (t == NodeKind::IfStmt) return withSource(compileIf(stmt), stmt);
    if (t == NodeKind::Break || t == NodeKind::Continue) return withSource(JsObject{{kTypeKey, t}}, stmt);
    if (t == NodeKind::Return) {
        JsObject node{{kTypeKey, NodeKind::Return}};
        if (isTruthy(stmt.value(kValueKey))) {
            reportReadsBeforeLet(stmt.value(kValueKey));
            node.insert(kValueKey, evalExpr(stmt.value(kValueKey)));
        }
        return withSource(std::move(node), stmt);
    }
    if (t == NodeKind::MaybeStmt) {
        const JsText maybeKey = nextOccurrence(u"maybe");
        const bool taken = maybeDecision(stmt, maybeKey);
        recordDecision(u"maybe", scopedKey({maybeKey}), taken);
        const int savedTemp = tempIndex_;
        const size_t savedDecisions = compileDecisions_.size();
        keyScope_.append(maybeKey);
        JsArray body = compileBlock(stmt.value(u"body"));
        keyScope_.pop_back();
        if (!taken) {
            // Validated, then dropped.
            body.clear();
            rewindTemps(savedTemp);
            compileDecisions_.resize(savedDecisions);
        }
        return withSource(branchPlan(taken, body), stmt);
    }
    // Any other statement is a chain. Only a hand-built AST can hold a
    // statement with no chain here (block `let`s compile through
    // compileBlock); the reference then reads `stmt.chain[0]` and raises this
    // TypeError.
    if (!stmt.value(u"chain").isArray()) {
        throw JsError(u"TypeError", u"Cannot read properties of undefined (reading '0')");
    }
    const JsArray links = stmt.value(u"chain").toArray();
    if (links.size() == 1 && nodeType(links.first()) == NodeKind::Use && !hasTarget(stmt, u"write")
        && !hasTarget(stmt, u"write3d")) {
        const JsObject use = links.first().toObject();
        const JsText useKey = JsText(u"use@") + useKeyName(use);
        const std::optional<JsObject> decl = resolvePartTarget(use, useKey);
        recordDecision(u"use", scopedKey({useKey}), decl ? decl->value(kNameKey) : JsValue(JsValue::Null));
        JsArray body;
        if (decl) {
            withPart(*decl, use, useKey, [&](const JsArray& items, const DeclareLet& declare) {
                for (const JsValue& itemVal : items) {
                    const JsObject item = itemVal.toObject();
                    const JsText itemType = nodeType(itemVal);
                    if (itemType == NodeKind::VarAssign) {
                        declare(item);
                    } else if (itemType == NodeKind::MaybeStmt || itemType == NodeKind::IfStmt
                               || hasTarget(item, u"write") || hasTarget(item, u"write3d")) {
                        const JsValue compiled = compileStmt(item);
                        if (!compiled.isUndefined()) body.append(compiled);
                    } else {
                        pushDiag(u"S005", use,
                                 JsText(u"part '%1' continues a chain; use it in a chain")
                                     .arg(decl->value(kNameKey).toString()));
                    }
                }
            });
        }
        return withSource(branchPlan(true, body), stmt);
    }
    // compileChainStatement returns an EMPTY object as its "null plan"
    // sentinel (the missing-write() error path -- JS `return null`); a
    // real plan always has at least a "chain" key, so emptiness alone
    // distinguishes the two cases.
    const JsObject compiled = compileChainStatement(stmt);
    if (compiled.isEmpty()) return JsValue(JsValue::Undefined);
    // A chain with a use or a maybe is written back from its source, never
    // from its expansion.
    return hasStructure(links) ? withSource(compiled, stmt) : compiled;
}

JsObject Validator::compileChainStatement(const JsObject& stmt) {
    JsArray chain;
    reportReadsBeforeLet(stmt.value(u"chain"));
    const JsArray stmtChain = stmt.value(u"chain").toArray();
    const bool hasWrite = hasTarget(stmt, u"write") || hasTarget(stmt, u"write3d");

    if (!hasWrite && isStarterChain(JsObject{{kTypeKey, NodeKind::Chain}, {u"chain", stmtChain}})) {
        pushDiag(JsText(u"S006"), stmtChain.isEmpty() ? JsValue(JsValue::Undefined) : stmtChain.first());
    }
    if (!hasWrite) {
        pushDiag(JsText(u"S001"), stmtChain.isEmpty() ? JsValue(JsValue::Undefined) : stmtChain.first(),
                  JsText(u"Chain must have explicit write() or write3d() target"));
        return JsObject(); // null plan (JS `return null`)
    }

    const JsValue writeVal = stmt.value(u"write");
    const JsText writeName = writeVal.isObject() ? writeVal.toObject().value(kNameKey).toString() : JsText();

    JsValue write3dTarget = JsValue(JsValue::Null);
    if (hasTarget(stmt, u"write3d")) {
        const JsObject w3 = stmt.value(u"write3d").toObject();
        write3dTarget = JsObject{
            {u"tex3d", JsObject{{u"kind", u"vol"}, {kNameKey, surfaceName(w3.value(u"tex3d"))}}},
            {u"geo", JsObject{{u"kind", u"geo"}, {kNameKey, surfaceName(w3.value(u"geo"))}}},
        };
    }

    const int finalIndex = processChain(chain, stmtChain, -1, false, writeName);

    JsValue writeSurf = JsValue(JsValue::Null);
    if (writeVal.isObject()) {
        writeSurf = JsObject{{u"kind", u"output"}, {kNameKey, writeVal.toObject().value(kNameKey)}};
    }

    JsObject plan;
    plan.insert(JsText(u"chain"), chain);
    plan.insert(JsText(u"write"), writeSurf);
    plan.insert(JsText(u"write3d"), write3dTarget);
    plan.insert(JsText(u"final"), finalIndex < 0 ? JsValue(JsValue::Null) : JsValue(finalIndex));
    plan.insert(JsText(u"states"), JsArray()); // no validatorHooks are ever registered (dead feature)
    plan.insert(JsText(u"leadingComments"), stmt.value(u"leadingComments"));
    return plan;
}

// ---------------------------------------------------------------- chain flattening (reference/02 SS5)

// A step of a builtin: read, write or a subchain bracket.
JsObject builtinStep(const char16_t* op, const JsObject& args, int from, int temp, const JsObject& original) {
    JsObject step;
    step.insert(JsText(u"op"), op);
    step.insert(kArgsKey, args);
    step.insert(JsText(u"from"), from == -1 ? JsValue(JsValue::Null) : JsValue(from));
    step.insert(JsText(u"temp"), temp);
    step.insert(JsText(u"builtin"), true);
    step.insert(JsText(u"leadingComments"), original.value(u"leadingComments"));
    return step;
}

int Validator::processChain(JsArray& chain, const JsArray& calls, int input, bool allowStarterless,
                             const JsText& writeName, SplitOrigins* splitOrigins) {
    SplitOrigins ownOrigins;
    SplitOrigins& chainSplitOrigins = splitOrigins ? *splitOrigins : ownOrigins;
    int current = input;
    // Append a builtin's step, with the element id it may carry.
    const auto appendBuiltin = [&](const char16_t* op, JsObject args, int from, const JsObject& original) {
        const int idx = tempIndex_++;
        std::optional<ElementIdRecord> id;
        resolveElementId(original.value(kIdKey), original, args, id);
        if (id) elementIdRecords_.insert_or_assign(idx, *id);
        chain.append(builtinStep(op, args, from, idx, original));
        return idx;
    };
    for (const JsValue& originalVal : calls) {
        const JsObject original = originalVal.toObject();
        const JsText ot = original.value(kTypeKey).toString();

        if (ot == NodeKind::MaybeTail) {
            const JsText maybeKey = nextOccurrence(u"maybe");
            const bool taken = maybeDecision(original, maybeKey);
            recordDecision(u"maybe", scopedKey({maybeKey}), taken);
            const size_t savedChain = chain.size();
            const int savedTemp = tempIndex_;
            const size_t savedDecisions = compileDecisions_.size();
            keyScope_.append(maybeKey);
            const int end = processChain(chain, original.value(u"body").toArray(), current, allowStarterless, writeName,
                                         &chainSplitOrigins);
            keyScope_.pop_back();
            if (taken) {
                current = end;
            } else {
                // Validated, then dropped.
                chain.resize(savedChain);
                rewindTemps(savedTemp);
                compileDecisions_.resize(savedDecisions);
            }
            continue;
        }

        if (ot == NodeKind::Use) {
            const JsText useKey = JsText(u"use@") + useKeyName(original);
            const std::optional<JsObject> decl = resolvePartTarget(original, useKey);
            recordDecision(u"use", scopedKey({useKey}), decl ? decl->value(kNameKey) : JsValue(JsValue::Null));
            if (!decl) continue;
            withPart(*decl, original, useKey, [&](const JsArray& items, const DeclareLet& declare) {
                for (const JsValue& itemVal : items) {
                    const JsObject item = itemVal.toObject();
                    const JsText itemType = nodeType(itemVal);
                    if (itemType == NodeKind::VarAssign) {
                        declare(item);
                    } else if (itemType == NodeKind::ChainTail
                               || (item.value(u"chain").isArray() && !hasTarget(item, u"write")
                                   && !hasTarget(item, u"write3d"))) {
                        current = processChain(chain, item.value(u"chain").toArray(), current, allowStarterless,
                                               writeName, &chainSplitOrigins);
                    } else {
                        pushDiag(u"S005", original,
                                 JsText(u"part '%1' holds whole chains; use it as a statement, not in a chain")
                                     .arg(decl->value(kNameKey).toString()));
                    }
                }
            });
            continue;
        }

        // read() builtin -- a STARTER node; illegal to chain inline.
        if (ot == NodeKind::Read) {
            if (current != -1) {
                pushDiag(JsText(u"S001"), originalVal,
                          JsText(u"read() is a starter node and cannot be chained inline. Use standalone "
                                         "read() to start a new chain."));
                continue;
            }
            if (containsRandom(original.value(u"surface"))) {
                pushDiag(JsText(u"S013"), originalVal, JsText(u"A random call cannot choose a surface"));
                continue;
            }
            const JsValue surface = toSurface(original.value(u"surface"));
            if (surface.isUndefined()) {
                pushDiag(JsText(u"S001"), originalVal, JsText(u"read() requires a valid surface reference"));
                continue;
            }
            JsObject stepArgs{{u"tex", surface}};
            if (original.value(kSkipKey).toBool(false)) stepArgs.insert(kSkipKey, true);
            current = appendBuiltin(u"_read", stepArgs, -1, original);
            continue;
        }

        // read3d() two-arg starter form (single-arg read3d() is handled
        // inside volume/geometry param resolution, not here).
        if (ot == NodeKind::Read3D && hasTarget(original, u"geo")) {
            if (current != -1) {
                pushDiag(JsText(u"S001"), originalVal,
                          JsText(u"read3d() is a starter node and cannot be chained inline. Use standalone "
                                         "read3d() to start a new chain."));
                continue;
            }
            const JsValue tex3d = make3dRef(original.value(u"tex3d"), JsText(u"vol"));
            const JsValue geo = make3dRef(original.value(u"geo"), JsText(u"geo"));
            if (tex3d.isUndefined() || geo.isUndefined()) {
                pushDiag(JsText(u"S001"), originalVal, JsText(u"read3d() as starter requires tex3d and geo references"));
                continue;
            }
            JsObject stepArgs{{u"tex3d", tex3d}, {u"geo", geo}};
            if (original.value(kSkipKey).toBool(false)) stepArgs.insert(kSkipKey, true);
            current = appendBuiltin(u"_read3d", stepArgs, -1, original);
            continue;
        }

        // write() builtin -- chainable, requires an input.
        if (ot == NodeKind::Write) {
            const JsValue surface = toSurface(original.value(u"surface"));
            if (surface.isUndefined()) {
                pushDiag(JsText(u"S001"), originalVal, JsText(u"write() requires a valid surface reference"));
                continue;
            }
            if (current == -1) {
                pushDiag(JsText(u"S005"), originalVal, JsText(u"write() requires an input - cannot be first in chain"));
                continue;
            }
            current = appendBuiltin(u"_write", JsObject{{u"tex", surface}}, current, original);
            continue;
        }

        // write3d() chain node.
        if (ot == NodeKind::Write3D) {
            const JsValue tex3d = make3dRef(original.value(u"tex3d"), JsText(u"vol"));
            const JsValue geo = make3dRef(original.value(u"geo"), JsText(u"geo"));
            if (tex3d.isUndefined() || geo.isUndefined()) {
                pushDiag(JsText(u"S001"), originalVal, JsText(u"write3d() requires tex3d and geo references"));
                continue;
            }
            if (current == -1) {
                pushDiag(JsText(u"S005"), originalVal, JsText(u"write3d() requires an input - cannot be first in chain"));
                continue;
            }
            current = appendBuiltin(u"_write3d", JsObject{{u"tex3d", tex3d}, {u"geo", geo}}, current, original);
            continue;
        }

        // subchain() -- first-class grouping bracket. NOTE: no
        // "iterations" field anywhere (see file header).
        if (ot == NodeKind::Subchain) {
            // Surface parser-attached subchain-argument reports
            // once per subchain node, in source order.
            for (const JsValue& report : original.value(u"subchainArgumentDiagnostics").toArray()) {
                if (!report.isObject()) continue;
                const JsObject rep = report.toObject();
                JsObject diag;
                diag.insert(JsText(u"code"), rep.value(u"code"));
                diag.insert(JsText(u"message"), rep.value(u"message"));
                diag.insert(JsText(u"severity"), rep.value(u"severity"));
                diag.insert(JsText(u"nodeId"), original.value(u"id"));
                diag.insert(JsText(u"location"), rep.value(u"location"));
                diagnostics_.append(diag);
            }
            if (current == -1) {
                pushDiag(JsText(u"S005"), originalVal, JsText(u"subchain() requires an input - cannot be first in chain"));
                continue;
            }
            const JsObject bracket{{kNameKey, original.value(kNameKey)}, {u"id", original.value(u"id")}};
            const int beginIdx = tempIndex_++;
            chain.append(builtinStep(u"_subchain_begin", bracket, current, beginIdx, original));
            current = processChain(chain, original.value(u"body").toArray(), beginIdx, false, writeName,
                                   &chainSplitOrigins);
            const int endIdx = tempIndex_++;
            chain.append(builtinStep(u"_subchain_end", bracket, current, endIdx, JsObject()));
            current = endIdx;
            continue;
        }

        current = compileElement(chain, original, current, allowStarterless, writeName, chainSplitOrigins);
    }
    return current;
}

// The name an input's draws are keyed by: its first name, on the op the
// element was migrated from if it was.
JsText Validator::Element::paramKey(const JsText& name) const {
    if (splitStep) return drawKeySplitParamName(originOp, opName, name);
    return drawKeyParamName(originOp.isEmpty() ? opName : originOp, name);
}

// How an element draws: its names, and the key and seed of its draws.
void Validator::nameElement(Element& element, bool heldByLet, SplitOrigins& splitOrigins) {
    const JsObject& call = element.call;
    const JsObject& original = element.original;
    const bool mergeOrigin = !element.originOp.isEmpty() && isMergeOrRenameOrigin(element.originOp, element.opName);
    element.splitStep =
        !element.originOp.isEmpty() && !mergeOrigin && isValidSplitOrigin(element.originOp, element.opName);
    if (element.splitStep) {
        const auto parent = splitOrigins.find(element.originOp);
        if (parent != splitOrigins.end()) {
            element.draws = parent->second;
            return;
        }
    }
    ElementDraws& out = element.draws;
    const JsObject kwargs = kwargsOf(call);
    const JsValue idNode = kwargs.value(kIdKey);
    // A let used inside a part instance it is not written in draws under that
    // instance's scope, so instances differ, and under `outer`, so it stays
    // apart from the part's own lets.
    const bool hasLetKey = hasMark(call, kLetKey);
    const JsText written = call.value(kLetKey).toString();
    const JsText writtenScope = call.value(kLetScope).toString();
    const bool outerLet = hasLetKey && call.value(kLetBody).toString() != partScope();
    const JsText letKey = outerLet ? draws::joinKey({partScope(), u"outer", writtenScope, written})
                                   : draws::joinKey({writtenScope, written});
    if (heldByLet) {
        out.occurrence = hasMark(call, kLetOccurrence) ? call.value(kLetOccurrence).toString() : occurrenceOf(call);
        out.keyName = hasLetKey ? letKeyName(call, idNode, original) : out.occurrence;
    } else {
        out.occurrence = nextOccurrence(occurrenceOf(call));
        out.keyName = keyNameFor(out.occurrence, idNode, original);
    }
    if (!idNode.isUndefined()
        && std::any_of(usePath_.begin(), usePath_.end(), [](const UseName& use) { return !use.hasId; })) {
        pushDiag(u"S001", original, u"an _id: inside a part needs an _id: on every use of that part");
    }
    // `_seed:` gives the element a scope of its own: its draws use that seed,
    // and their keys restart at the element.
    element.seed = ownSeed(kwargs, original, true);
    out.callSeed = element.seed.value_or(scopeSeed());
    out.restartsKeys = element.seed.has_value();
    // A key that already carries its scope: an element of a let, a value
    // written inside one, or a value inside an element with `_seed:`, whose
    // keys restart there.
    const Absolute parent = valueKeys_.empty() ? Absolute::No : valueKeys_.back().absolute;
    out.absoluteKey =
        !out.restartsKeys && (hasLetKey || parent == Absolute::Seed || (heldByLet && parent == Absolute::Let));
    out.absoluteKind = out.restartsKeys || parent == Absolute::Seed ? Absolute::Seed
        : out.absoluteKey                                           ? Absolute::Let
                                                                    : Absolute::No;
    const JsText keyOp = drawKeyEffectName(element.originOp.isEmpty() ? element.opName : element.originOp);
    const JsText named = keyOp + u'@' + out.keyName;
    if (out.restartsKeys) out.elementKey = keyOp;
    else if (hasLetKey) out.elementKey = draws::joinKey({letKey, named});
    else if (!valueKeys_.empty()) out.elementKey = valueKeys_.back().key + u"/e:" + keyOp;
    else out.elementKey = named;
    // The element's key without the scope it is used in, for a value written
    // where a let is called: that value draws in the scope it is written in.
    if (!hasLetKey) out.elementKeyHere = out.elementKey;
    else if (outerLet) out.elementKeyHere = draws::joinKey({u"outer", writtenScope, written, named});
    else out.elementKeyHere = draws::joinKey({written, named});
    // Unseeded effect seeds inherit with a seed directive, or inside a
    // `_seed:` scope.
    element.inherits = hasSeedDirective_ || out.restartsKeys || inOwnSeed();
    if (mergeOrigin) splitOrigins.insert_or_assign(element.originOp, out);
}

// A regular effect call (reference/02 SS5.2). Returns the chain's new end.
int Validator::compileElement(JsArray& chain, const JsObject& original, int current, bool allowStarterless,
                              const JsText& writeName, SplitOrigins& splitOrigins) {
    Element element;
    element.original = original;
    element.call = resolveCall(original).toObject();
    const JsObject& call = element.call;
    const JsValue callNs = call.value(kNamespaceKey);
    element.opName = opNameOf(call);
    element.spec = element.opName.isEmpty() ? nullptr : reg_.getOp(element.opName);
    if (!element.spec) {
        pushDiag(JsText(u"S001"), original, JsText(u"Unknown effect: '%1'").arg(call.value(kNameKey).toVariant()));
        return current;
    }
    const JsText& opName = element.opName;
    const JsText aliasWarning = reg_.checkEffectAlias(opName);
    if (!aliasWarning.isEmpty()) pushDiag(JsText(u"S008"), original, aliasWarning);
    const JsValue from = current == -1 ? JsValue(JsValue::Null) : JsValue(current);

    if (opName == JsText(u"prev")) {
        const int idx = tempIndex_++;
        JsObject step;
        step.insert(JsText(u"op"), opName);
        step.insert(kArgsKey, JsObject{{u"tex", JsObject{{u"kind", u"output"}, {kNameKey, writeName}}}});
        step.insert(JsText(u"from"), from);
        step.insert(JsText(u"temp"), idx);
        step.insert(kNamespaceKey, buildNamespaceSnapshot(callNs));
        step.insert(JsText(u"leadingComments"), original.value(u"leadingComments"));
        chain.append(step);
        return idx;
    }

    // An element that comes from a let is written in the let, at any depth,
    // or is the let's call applied where the let's name is called. It was
    // counted at the let (see declareVar), and an element of the let's chain
    // draws under the let's key with the name it was given there, or its
    // `_id:`.
    const bool heldByLet = hasMark(original, kHeldByLet) || hasMark(call, kHeldByLet)
        || letCallPositions_.contains(sourcePosition(original));
    element.originOp = validDrawOrigin(call, opName);
    nameElement(element, heldByLet, splitOrigins);

    const bool starter = reg_.isStarterOp(opName);
    if (current == -1 && !starter && !(allowStarterless && surfacePassthroughCalls().contains(opName))) {
        pushDiag(JsText(u"S005"), original);
        return current;
    }
    const bool starterHasInput = starter && current != -1;
    if (starterHasInput && isLegacy1x_) pushDiag(JsText(u"S005"), original);
    element.takesInput = starterHasInput && !isLegacy1x_;

    resolveArgs(chain, element, writeName);

    // resolveCall returns the original call's keywords when its name holds no
    // call. In JS the alias renames then change the object rawKwargs holds.
    const JsValue symbol = symbols_.value(original.value(kNameKey).toString());
    if (nodeType(symbol) != NodeKind::Call && original.value(kKwargsKey).isObject()) {
        element.original.insert(kKwargsKey, element.resolvedKwargs);
    }

    const int idx = tempIndex_++;
    if (element.id) elementIdRecords_.insert_or_assign(idx, *element.id);
    JsObject step;
    step.insert(JsText(u"op"), opName);
    step.insert(kArgsKey, element.args);
    step.insert(JsText(u"from"), starterHasInput && isLegacy1x_ ? JsValue(JsValue::Null) : from);
    step.insert(JsText(u"temp"), idx);
    // The element's names, for a host that names it, and its use path in a
    // part body. A step whose element comes from a let has none.
    if (!heldByLet) {
        step.insert(JsText(u"occurrence"), element.draws.occurrence);
        step.insert(JsText(u"keyName"), element.draws.keyName);
        if (!usePath_.empty()) {
            JsArray path;
            for (const UseName& use : usePath_) path.append(use.name);
            step.insert(JsText(u"usePath"), path);
        }
    }
    step.insert(kNamespaceKey, buildNamespaceSnapshot(callNs));
    step.insert(JsText(u"leadingComments"), original.value(u"leadingComments"));
    if (!kwargsOf(original).isEmpty()) step.insert(JsText(u"rawKwargs"), element.original.value(kKwargsKey));
    if (!element.argSources.isEmpty()) step.insert(JsText(u"argSources"), element.argSources);
    if (!element.randomSources.isEmpty()) step.insert(JsText(u"randomSources"), element.randomSources);
    if (!element.authoredSeeds.isEmpty()) step.insert(JsText(u"authoredSeeds"), element.authoredSeeds);
    if (!element.inheritedSeeds.isEmpty()) step.insert(JsText(u"inheritedSeeds"), element.inheritedSeeds);
    if (element.takesInput) {
        step.insert(JsText(u"inlineStarter"), true);
        if (!element.authoredInputs.isEmpty()) step.insert(JsText(u"authoredInputs"), element.authoredInputs);
    }
    recordLetCall(element, step);
    if (!symbolLets_.empty() || !letSources_.isEmpty()) {
        step.define_hidden(JsText(u"letBindings"), scopeObject(symbolLets_));
    }
    if (!partUseIds_.empty()) step.define_hidden(JsText(u"partUseKey"), partUseKey());
    recordSourceCall(element, step);
    chain.append(step);
    return idx;
}

JsObject Validator::scopeObject(const LetScope& scope) {
    JsObject out;
    for (const auto& [name, binding] : scope) out.insert(name, binding);
    return out;
}

// A call of a let's name, for a save to write back by name. Hidden, so the
// compiled output is unchanged.
void Validator::recordLetCall(const Element& element, JsObject& step) {
    const auto kept = [&](const JsText& mark) {
        return hasMark(element.call, mark) ? element.call.value(mark) : element.original.value(mark);
    };
    const JsValue name = kept(kLetCallName);
    if (!isTruthy(name)) return;
    step.define_hidden(JsText(u"letCall"), name);
    step.define_hidden(JsText(u"letCallOp"), element.opName);
    // The parameters written where the let is called; the let supplies the
    // others.
    const JsValue site = kept(kLetCallSite);
    JsArray keys;
    for (const Binding& binding : element.bindings.bound) {
        if (binding.node.isObject() && !site.isUndefined() && binding.node.toObject().value(kLetCallSite) == site) {
            keys.append(binding.def->name);
        }
    }
    step.define_hidden(JsText(u"letCallKeys"), keys);
    const JsValue idNode = kwargsOf(element.call).value(kIdKey);
    if (idNode.isObject() && hasMark(idNode.toObject(), kLetIdOrigin)) {
        step.define_hidden(JsText(u"letCallIdFromLet"), true);
    }
    if (isTruthy(kept(kLetDrawOpFromLet))) step.define_hidden(JsText(u"letCallDrawOpFromLet"), true);
    if (isTruthy(kept(kLetSkips))) step.define_hidden(JsText(u"letSkips"), true);
    // The values the call compiled to, so a save can tell which a host has
    // changed in place since.
    JsObject values;
    for (const JsText& key : element.args.keys()) values.insert(key, argValueKey(element.args.value(key)));
    step.define_hidden(JsText(u"letCallArgs"), values);
}

// The call a step was written as, for the unparser.
void Validator::recordSourceCall(const Element& element, JsObject& step) {
    step.define_hidden(JsText(u"sourceCall"), completeNodeIdentities(element.original.raw(), lastIdentity_));
    // A resolved value can lose its let name (notably a colour becomes an
    // array). Keep its original value so the unparser can preserve an
    // unchanged authored let, while still writing a host edit as a literal.
    const JsObject kwargs = kwargsOf(element.original);
    JsObject sourceArgValues;
    for (const JsText& key : kwargs.keys()) {
        if (nodeType(kwargs.value(key)) == NodeKind::Ident && element.args.contains(key)) {
            sourceArgValues.insert(key, argValueKey(element.args.value(key)));
        }
    }
    if (!sourceArgValues.isEmpty()) step.define_hidden(JsText(u"sourceArgValues"), sourceArgValues);
    // Which parameters each positional of the written call gave. A let's own
    // positionals come before them.
    const std::ptrdiff_t written = std::ssize(element.original.value(kArgsKey).toArray());
    const std::ptrdiff_t held = std::ssize(element.call.value(kArgsKey).toArray()) - written;
    std::vector<std::pair<std::ptrdiff_t, JsArray>> params;
    for (const Binding& binding : element.bindings.bound) {
        const std::ptrdiff_t position = binding.position - held;
        if (binding.position < 0 || position < 0) continue;
        auto found = std::find_if(params.begin(), params.end(), [&](const auto& item) { return item.first == position; });
        if (found == params.end()) found = params.insert(params.end(), {position, JsArray()});
        found->second.append(binding.def->name);
    }
    if (params.empty()) return;
    JsArray positional;
    for (const auto& [position, names] : params) {
        positional.append(JsArray{JsValue(static_cast<double>(position)), names});
    }
    step.define_hidden(JsText(u"sourcePositionalParams"), positional);
}

// ---------------------------------------------------------------- argument resolution (reference/02 SS6)

bool matchesRefPattern(const JsText& name, const JsText& prefix) {
    if (name.size() != prefix.size() + 1 || !name.startsWith(prefix)) return false;
    const char16_t d = name.at(prefix.size());
    return d >= u'0' && d <= u'7';
}

// Bind a call's arguments to its op's parameters: each parameter's keyword or
// positional node, unsubstituted, or the component of a positional hex colour
// that splats over r, g and b.
Validator::Bindings Validator::bindArguments(const JsObject& call, const std::vector<ParamDef>& params,
                                             const JsObject* kwargs) {
    const JsArray positionals = call.value(kArgsKey).toArray();
    // Positionals fill the slots a keyword has not, in order. A call not
    // written in the mixed form binds each positional to the slot at its own
    // index instead: there a positional whose slot a keyword holds binds to
    // nothing.
    const JsValue splatLimit = call.value(kPositionalsByIndex);
    const bool byIndex = !kwargs || !splatLimit.isUndefined();
    size_t cursor = 0;
    // Members a positional hex colour has claimed but not yet reached.
    std::map<JsText, JsValue> splat;
    std::ptrdiff_t splatPosition = -1;
    Bindings out;
    for (size_t i = 0; i < params.size(); ++i) {
        const ParamDef& def = params[i];
        if (byIndex) cursor = i;
        const bool fromKeyword = kwargs && !kwargs->value(def.name).isUndefined();
        // A single positional hex colour claims a whole r/g/b triple, and a
        // keyword overrides its own member of it.
        const bool withinLimit = splatLimit.isUndefined() || static_cast<double>(cursor) < splatLimit.toDouble();
        if (withinLimit && cursor < positionals.size() && def.type != JsText(u"color") && def.name == JsText(u"r")
            && i + 2 < params.size() && params[i + 1].name == JsText(u"g") && params[i + 2].name == JsText(u"b")) {
            const JsValue positional = substitute(positionals[cursor]);
            if (nodeType(positional) == NodeKind::Color) {
                const JsArray value = positional.toObject().value(kValueKey).toArray();
                splatPosition = static_cast<std::ptrdiff_t>(cursor++);
                for (size_t k = 0; k < 3 && k < value.size(); ++k) splat[params[i + k].name] = value[k];
            }
        }
        const auto component = splat.find(def.name);
        if (!fromKeyword && component != splat.end()) {
            out.bound.push_back({&def, positionals[splatPosition], splatPosition, component->second});
        } else if (fromKeyword) {
            out.bound.push_back({&def, kwargs->value(def.name), -1, JsValue()});
        } else if (cursor < positionals.size()) {
            out.bound.push_back({&def, positionals[cursor], static_cast<std::ptrdiff_t>(cursor), JsValue()});
            ++cursor;
        } else {
            out.bound.push_back({&def, JsValue(), -1, JsValue()});
        }
    }
    out.consumed = byIndex ? params.size() : cursor;
    return out;
}

void Validator::resolveArgs(JsArray& chain, Element& element, const JsText& writeName) {
    const JsObject& call = element.call;
    const OpSpec& spec = *element.spec;
    const JsText& opName = element.opName;
    const ElementDraws& keyed = element.draws;
    JsObject& args = element.args;
    const JsText callName = call.value(kNameKey).toString();
    const bool hasKw = call.value(kKwargsKey).isObject();
    JsObject kw = kwargsOf(call);
    if (hasKw) {
        const JsList warnings = reg_.resolveParamAliases(opName, kw);
        for (const JsText& w : warnings) pushDiag(JsText(u"S007"), call, w);
        if (!warnings.isEmpty()) {
            if (const auto identity = objectIdentity(kw)) renamedKwargs_[*identity] = kw.raw();
        }
    }
    const bool absoluteDraws = keyed.restartsKeys || keyed.absoluteKey;
    JsSet<JsText> seen;
    std::vector<const ParamDef*> inheritable;
    element.bindings = bindArguments(call, spec.args, hasKw ? &kw : nullptr);

    for (const Binding& binding : element.bindings.bound) {
        const ParamDef& def = *binding.def;
        const JsText& argKey = def.name;
        const JsText& ty = def.type;
        // A splatted colour supplies this slot.
        if (!binding.splat.isUndefined()) {
            args.insert(argKey, binding.splat);
            continue;
        }
        JsValue node = substitute(binding.node);
        if (element.takesInput && !binding.node.isUndefined()
            && (ty == JsText(u"surface") || ty == JsText(u"volume") || ty == JsText(u"geometry"))) {
            element.authoredInputs.append(def.name);
        }
        if (kw.contains(def.name)) seen.insert(def.name);

        if (nodeType(node) == NodeKind::Chain) {
            const JsArray links = node.toObject().value(u"chain").toArray();
            if (std::any_of(links.begin(), links.end(), [](const JsValue& link) { return nodeType(link) != NodeKind::Call; })) {
                pushDiag(JsText(u"S001"), links.first(),
                         JsText(u"Chain for argument '%1' in %2() may contain only effect calls").arg(def.name, callName));
                args.insert(argKey, JsValue(JsValue::Null));
                continue;
            }
        }
        if (element.inherits && (def.name == JsText(u"seed") || def.inheritsSeed)) {
            if (node.isUndefined()) inheritable.push_back(&def);
            else element.authoredSeeds.append(def.name);
        }
        if (nodeType(node) == NodeKind::Func && sourceCallsRandom(node.toObject().value(u"src").toString())) {
            pushDiag(JsText(u"S013"), element.original,
                     JsText(u"A random call cannot be evaluated at run time, in '%1' of %2()").arg(def.name, callName));
            node = JsValue(JsValue::Undefined);
        }
        if (containsRandom(node)) {
            JsValue source = node;
            node = resolveRandomAt(source, draws::joinKey({keyed.elementKey, element.paramKey(def.name)}), keyed.callSeed,
                                   absoluteDraws, ty == JsText(u"int") ? JsText(u"S016") : JsText());
            if (!node.isUndefined()) element.randomSources.insert(argKey, source);
        } else if (node.isObject() && readsRandomLet(binding.node)
                   && (ty == JsText(u"color") || ty == JsText(u"boolean") || ty == JsText(u"vec2") || ty == JsText(u"vec3")
                       || ty == JsText(u"vec4") || automationFields().contains(nodeType(node)))) {
            // A random let was already drawn at its declaration. Keep the
            // authored expression beside the runtime value.
            element.randomSources.insert(argKey, binding.node);
        }

        // array literal -- additive numeric input form.
        if (nodeType(node) == NodeKind::ArrayLiteral) {
            JsArray value;
            bool allFinite = true;
            for (const JsValue& el : node.toObject().value(u"elements").toArray()) {
                if (nodeType(el) == NodeKind::Number) {
                    if (finiteArg(def, el, call)) value.append(el.toObject().value(kValueKey));
                    else allFinite = false;
                } else {
                    pushDiag(JsText(u"S002"), el,
                              JsText(u"Array element must be a number for '%1' in %2()").arg(def.name, callName));
                    value.append(0);
                }
            }
            if (!allFinite) {
                JsValue fallback = def.defaultValue;
                if (!fallback.isArray() && ty == JsText(u"vec3")) fallback = JsArray{0, 0, 0};
                else if (!fallback.isArray() && ty == JsText(u"vec4")) fallback = JsArray{0, 0, 0, 1};
                args.insert(argKey, fallback);
                continue;
            }
            args.insert(argKey, value);
            element.argSources.insert(argKey, JsText(u"array"));
            continue;
        }

        if (ty == JsText(u"surface")) {
            resolveSurfaceArg(chain, def, node, element, writeName);
        } else if (ty == JsText(u"color")) {
            resolveColorArg(def, node, call, args, argKey);
        } else if (ty == JsText(u"vec2")) {
            resolveVecArg(def, node, call, args, argKey, 2);
        } else if (ty == JsText(u"vec3")) {
            resolveVecArg(def, node, call, args, argKey, 3);
        } else if (ty == JsText(u"vec4")) {
            resolveVecArg(def, node, call, args, argKey, 4);
        } else if (ty == JsText(u"boolean")) {
            resolveBooleanArg(def, node, call, args, argKey);
        } else if (ty == JsText(u"member")) {
            JsList selectedPath;
            resolveMemberArg(def, node, call, args, argKey, &selectedPath);
            // The reference completes the path in the parser's own node.
            if (nodeType(node) == NodeKind::Member && !selectedPath.isEmpty()) {
                JsArray path;
                for (const JsText& segment : selectedPath) path.append(segment);
                if (const auto identity = objectIdentity(node)) memberPaths_.insert_or_assign(*identity, path);
                if (nodeType(kw.value(def.name)) == NodeKind::Member) {
                    JsObject member = kw.value(def.name).toObject();
                    member.insert(JsText(u"path"), path);
                    kw.insert(def.name, member);
                }
            }
        } else if (ty == JsText(u"volume")) {
            resolveVolumeOrGeometryArg(def, node, args, argKey, JsText(u"vol"));
        } else if (ty == JsText(u"geometry")) {
            resolveVolumeOrGeometryArg(def, node, args, argKey, JsText(u"geo"));
        } else if (ty == JsText(u"string")) {
            resolveStringArg(def, node, opName, element.original, args, argKey);
        } else {
            // numeric catch-all: int/float/palette/mat3/anything else
            // not one of the explicitly dispatched types.
            resolveNumericArg(def, node, call, spec, args, argKey, keyed.callSeed);
        }
    }
    resolveMetaArgs(element, kw, inheritable, seen);

    // unknown-kwarg sweep.
    for (auto it = kw.constBegin(); it != kw.constEnd(); ++it) {
        if (seen.contains(it.key())) continue;
        pushDiag(JsText(u"S001"), it.value(), JsText(u"Unknown argument '%1' for %2()").arg(it.key(), callName));
    }
    // Positionals left over after every slot is filled correspond to no
    // parameter.
    const JsArray callArgs = call.value(kArgsKey).toArray();
    if (element.bindings.consumed < callArgs.size()) {
        const JsValue extra = callArgs[element.bindings.consumed];
        pushDiag(JsText(u"S009"), isTruthy(extra) ? extra : JsValue(call),
                 JsText(u"Too many positional arguments for %1(): '%2' takes %3")
                     .arg(callName, callName, js::numberToString(static_cast<double>(spec.args.size()))));
    }
    element.resolvedKwargs = kw;
}

// The keywords that set an element, not a parameter, and the seeds the element
// inherits.
void Validator::resolveMetaArgs(Element& element, const JsObject& kw, const std::vector<const ParamDef*>& inheritable,
                                JsSet<JsText>& seen) {
    JsObject& args = element.args;
    const ElementDraws& keyed = element.draws;
    // The element's own seed is kept for the unparser.
    if (kw.contains(kSeedKey)) {
        if (element.seed) args.insert(kSeedKey, *element.seed);
        seen.insert(kSeedKey);
    }

    // Effect seeds the program did not set inherit from the scope's seed: a
    // draw over the parameter's whole-number range.
    for (const ParamDef* def : inheritable) {
        if (!def->minValue.isDouble() || !def->maxValue.isDouble() || !std::isfinite(def->minValue.toDouble())
            || !std::isfinite(def->maxValue.toDouble())) {
            continue;
        }
        const std::vector<JsString> segments{keyed.elementKey, element.paramKey(def->name), u"inherit"};
        const JsText key = keyed.restartsKeys || keyed.absoluteKey ? JsText(draws::joinKey(segments)) : scopedKey(segments);
        draws_ = true;
        args.insert(def->name, draws::randIntFrom(draws::drawU32(keyed.callSeed, key), std::ceil(def->minValue.toDouble()),
                                                  std::floor(def->maxValue.toDouble())));
        element.inheritedSeeds.insert(def->name, true);
    }

    // _id meta-argument (element identity for persistent state keying).
    if (kw.contains(kIdKey)) {
        resolveElementId(kw.value(kIdKey), element.call, args, element.id);
        seen.insert(kIdKey);
    }

    // _drawOp meta-argument: the op a migrated element's draws are keyed by.
    if (kw.contains(kDrawOpKey)) {
        const JsValue originNode = kw.value(kDrawOpKey);
        const JsObject originObject = originNode.toObject();
        const JsValue at = isTruthy(originObject.value(kLocKey)) ? originNode : JsValue(element.original);
        if (containsRandom(originNode)) {
            pushDiag(JsText(u"S013"), element.original,
                     JsText(u"A random call cannot set _drawOp: it must be a literal string"));
        } else if (nodeType(originNode) != NodeKind::String || originObject.contains(kVarRefKey)
                   || !originObject.value(kValueKey).isString()) {
            pushDiag(JsText(u"S001"), at, JsText(u"_drawOp must be a literal string naming a migrated effect op"));
        } else {
            const JsText origin = decodeJsonStringLiteralContent(originObject.value(kValueKey).toString());
            if (isValidDrawOrigin(origin, element.opName)) {
                args.insert(kDrawOpKey, origin);
            } else {
                pushDiag(JsText(u"S001"), at,
                         JsText(u"_drawOp '%1' is not a recorded migration origin for '%2'").arg(origin, element.opName));
            }
        }
        seen.insert(kDrawOpKey);
    }

    // _skip meta-argument (reference/02 SS6.14).
    if (kw.contains(kSkipKey)) {
        const JsValue skipNode = kw.value(kSkipKey);
        if (containsRandom(skipNode)) {
            pushDiag(JsText(u"S013"), element.original, JsText(u"A random call cannot set _skip"));
        }
        args.insert(kSkipKey, nodeType(skipNode) == NodeKind::Boolean && skipNode.toObject().value(kValueKey).toBool());
        seen.insert(kSkipKey);
    }
}

// A let used by name is already substituted here, including when used
// positionally. A name that resolved to a literal carries its source tag.
bool hasEffectExpressionArgument(const JsValue& nodeVal) {
    const JsObject node = nodeVal.toObject();
    const JsText type = nodeType(nodeVal);
    if (type == NodeKind::Chain) {
        const JsArray chain = node.value(u"chain").toArray();
        return std::any_of(chain.begin(), chain.end(), hasEffectExpressionArgument);
    }
    if (type != NodeKind::Call) return false;
    const auto isExpression = [](const JsValue& value) {
        const JsText kind = nodeType(value);
        return kind == NodeKind::Call || kind == NodeKind::Chain || kind == NodeKind::Ident
            || (value.isObject() && isTruthy(value.toObject().value(kVarRefKey)));
    };
    const JsArray args = node.value(kArgsKey).toArray();
    if (std::any_of(args.begin(), args.end(), isExpression)) return true;
    const JsObject kwargs = kwargsOf(node);
    const JsList keys = kwargs.keys();
    return std::any_of(keys.begin(), keys.end(), [&](const JsText& key) { return isExpression(kwargs.value(key)); });
}

// 6.1 surface
void Validator::resolveSurfaceArg(JsArray& chain, const ParamDef& def, const JsValue& node,
                                   Element& element, const JsText& writeName) {
    const JsObject& call = element.call;
    JsObject& args = element.args;
    const JsText& argKey = def.name;
    if (nodeType(node) == NodeKind::String) {
        pushDiag(JsText(u"S001"), node, JsText(u"String literal not allowed for surface parameter '%1'").arg(def.name));
        JsValue dflt = JsValue(JsValue::Null);
        if (def.defaultValue.isString()) {
            JsObject ident;
            ident.insert(JsText(u"type"), NodeKind::Ident);
            ident.insert(JsText(u"name"), def.defaultValue);
            const JsValue s = toSurface(ident);
            if (!s.isUndefined()) dflt = s;
        }
        args.insert(argKey, dflt);
        return;
    }
    JsValue surf = JsValue(JsValue::Undefined);
    bool invalidStarterChain = false;
    const JsValue starter = node.isUndefined() ? JsValue(JsValue::Undefined) : getStarterInfo(node);

    rejectValueId(node);
    if (nodeType(node) == NodeKind::Read && node.toObject().value(JsText(u"surface")).isObject()) {
        surf = toSurface(node.toObject().value(JsText(u"surface")));
    }
    const JsValue inlineSurface = !surf.isUndefined() ? surf : callToSurface(node);
    if (!inlineSurface.isUndefined()) {
        surf = inlineSurface;
    } else if (nodeType(node) == NodeKind::Chain || nodeType(node) == NodeKind::Call) {
        // The effect draws under the key of the value it is passed as.
        const ElementDraws& keyed = element.draws;
        const bool inLet = writtenInLet(node);
        valueKeys_.push_back({draws::joinKey({inLet ? keyed.elementKey : keyed.elementKeyHere, element.paramKey(argKey)}),
                              keyed.absoluteKind == Absolute::Seed || inLet ? keyed.absoluteKind : Absolute::No});
        seedScopes_.push_back({keyed.callSeed, keyed.restartsKeys || inOwnSeed()});
        const JsArray links = nodeType(node) == NodeKind::Chain ? node.toObject().value(u"chain").toArray() : JsArray{node};
        const int idx = processChain(chain, links, -1, true, writeName);
        valueKeys_.pop_back();
        seedScopes_.pop_back();
        if (idx != -1) surf = JsObject{{u"kind", u"temp"}, {u"index", idx}};
    } else if (!starter.isUndefined()) {
        pushDiag(JsText(u"S005"), starter.toObject().value(JsText(u"call")));
        invalidStarterChain = true;
    } else {
        surf = toSurface(node);
    }

    if (surf.isUndefined()) {
        if (invalidStarterChain) {
            args.insert(argKey, JsValue(JsValue::Null));
            return;
        }
        const bool hasDefault = def.defaultValue.isString();
        if (!hasDefault) {
            if (node.isUndefined()) {
                pushDiag(JsText(u"S001"), call,
                          JsText(u"Missing required surface argument '%1' for %2()")
                              .arg(def.name, call.value(JsText(u"name")).toString()));
            } else if (nodeType(node) == NodeKind::Ident
                       && !symbols_.contains(node.toObject().value(JsText(u"name")).toString())) {
                pushDiag(JsText(u"S003"), node,
                          JsText(u"Undefined variable '%1' for '%2' in %3()")
                              .arg(node.toObject().value(JsText(u"name")).toString(), def.name,
                                   call.value(JsText(u"name")).toString()));
            } else {
                const JsObject n = node.toObject();
                JsText nodeName;
                if (isTruthy(n.value(JsText(u"name")))) {
                    nodeName = n.value(JsText(u"name")).toString();
                } else if (n.value(JsText(u"path")).isArray()) {
                    JsList segs;
                    for (const JsValue& s : n.value(JsText(u"path")).toArray()) segs.append(s.toString());
                    nodeName = segs.join(u'.');
                } else if (isTruthy(n.value(JsText(u"value")))) {
                    const JsValue v = n.value(JsText(u"value"));
                    nodeName = v.isDouble() ? js::numberToString(v.toDouble()) : v.toVariant().toString();
                } else if (isTruthy(n.value(JsText(u"type")))) {
                    nodeName = n.value(JsText(u"type")).toString();
                } else {
                    nodeName = JsText(u"invalid");
                }
                pushDiag(JsText(u"S001"), node,
                          JsText(u"Invalid surface reference '%1' for '%2' in %3()")
                              .arg(nodeName, def.name, call.value(JsText(u"name")).toString()));
            }
        }
        if (hasDefault) {
            JsObject ident;
            ident.insert(JsText(u"type"), NodeKind::Ident);
            ident.insert(JsText(u"name"), def.defaultValue);
            const JsValue s = toSurface(ident);
            if (!s.isUndefined()) {
                surf = s;
            } else {
                JsObject pipe;
                pipe.insert(JsText(u"kind"), JsText(u"pipeline"));
                pipe.insert(JsText(u"name"), def.defaultValue);
                surf = pipe;
            }
        }
    }
    const JsValue letName = node.toObject().value(kVarRefKey);
    if (isTruthy(letName) && surf.toObject().value(u"kind") == JsText(u"temp")) {
        // Keep the source name beside the runtime temp, including for
        // positional arguments. A let whose expression has no effect argument
        // is written inline on save unless the program draws.
        JsObject named = surf.toObject();
        named.define_hidden(JsText(u"sourceLet"), letName);
        if (!hasEffectExpressionArgument(node)) named.define_hidden(JsText(u"sourceLetPlain"), true);
        surf = named;
    }
    args.insert(argKey, surf.isUndefined() ? JsValue(JsValue::Null) : surf);
}

// The finite-number rule every numeric component follows: S002 on Infinity
// and NaN. A let's value reaches its uses through a JSON copy, where a
// non-finite number is null.
bool Validator::finiteArg(const ParamDef& def, const JsValue& node, const JsObject& call) {
    const JsValue value = node.toObject().value(JsText(u"value"));
    if (value.isDouble() && std::isfinite(value.toDouble())) return true;
    pushDiag(JsText(u"S002"), node,
             JsText(u"Argument out of range for '%1' in %2() (got %3, requires a finite number)")
                 .arg(def.name, call.value(JsText(u"name")).toString(),
                      value.isDouble() ? js::numberToString(value.toDouble()) : JsText(u"null")));
    return false;
}

// The diagnostic of a colour or vector argument that gives no value: S003 for
// an unknown name, S002 for anything else, a state value included.
void Validator::pushUnusableArg(const ParamDef& def, const JsValue& node, const JsObject& call) {
    if (node.isUndefined() || node.isNull()) return;
    if (nodeType(node) == NodeKind::Ident && !stateValues().contains(node.toObject().value(JsText(u"name")).toString())) {
        pushDiag(JsText(u"S003"), node);
        return;
    }
    pushDiag(JsText(u"S002"), node,
             JsText(u"Argument out of range for '%1' in %2()").arg(def.name, call.value(JsText(u"name")).toString()));
}

// 6.2 color
void Validator::resolveColorArg(const ParamDef& def, const JsValue& node, const JsObject& call,
                                 JsObject& args, const JsText& argKey) {
    if (nodeType(node) == NodeKind::Call) {
        const JsObject ctor = node.toObject();
        const JsText name = ctor.value(JsText(u"name")).toString();
        const bool isVec3 = name == JsText(u"vec3");
        const JsArray parts = ctor.value(JsText(u"args")).toArray();
        if ((isVec3 || name == JsText(u"vec4")) && !ctor.value(JsText(u"kwargs")).isObject()
            && std::ssize(parts) == (isVec3 ? 3 : 4)) {
            // A colour constructor keeps the components it was given,
            // whatever the length of the parameter's default.
            JsArray components;
            bool allFinite = true;
            for (const JsValue& part : parts) {
                if (nodeType(part) == NodeKind::Number) {
                    if (finiteArg(def, part, call)) components.append(part.toObject().value(JsText(u"value")));
                    else allFinite = false;
                } else {
                    pushDiag(JsText(u"S002"), part,
                             JsText(u"Argument out of range for '%1' in %2()")
                                 .arg(def.name, call.value(JsText(u"name")).toString()));
                    components.append(0);
                }
            }
            args.insert(argKey, allFinite ? JsValue(components.raw()) : def.defaultValue);
            return;
        }
    }
    if (nodeType(node) == NodeKind::String) {
        pushDiag(JsText(u"S001"), node, JsText(u"String literal not allowed for color parameter '%1'").arg(def.name));
        args.insert(argKey, def.defaultValue);
        return;
    }
    if (nodeType(node) == NodeKind::Color) {
        // The parser gives a Color node its components only, so this is always
        // `.value`.
        args.insert(argKey, node.toObject().value(JsText(u"value")));
        return;
    }
    pushUnusableArg(def, node, call);
    args.insert(argKey, def.defaultValue);
}

// 6.3 / 6.4 vec2 / vec3 / vec4
void Validator::resolveVecArg(const ParamDef& def, const JsValue& node, const JsObject& call, JsObject& args,
                               const JsText& argKey, int n) {
    const JsText ctor = n == 2 ? JsText(u"vec2") : n == 3 ? JsText(u"vec3") : JsText(u"vec4");
    auto defaultOrZero = [&]() -> JsValue {
        if (def.defaultValue.isArray()) return def.defaultValue;
        JsArray z;
        for (int i = 0; i < n; ++i) z.append(0.0);
        if (n == 4) z[3] = 1.0;
        return z;
    };
    if (nodeType(node) == NodeKind::String) {
        pushDiag(JsText(u"S001"), node, JsText(u"String literal not allowed for %1 parameter '%2'").arg(ctor, def.name));
        args.insert(argKey, defaultOrZero());
        return;
    }
    if (nodeType(node) == NodeKind::Call && node.toObject().value(JsText(u"name")).toString() == ctor
        && (n != 2 || !node.toObject().value(JsText(u"kwargs")).isObject())
        && std::ssize(node.toObject().value(JsText(u"args")).toArray()) == n) {
        JsArray value;
        bool allFinite = true;
        for (const JsValue& a : node.toObject().value(JsText(u"args")).toArray()) {
            if (nodeType(a) == NodeKind::Number) {
                if (finiteArg(def, a, call)) value.append(a.toObject().value(JsText(u"value")));
                else allFinite = false;
            } else if (n == 3 && automationFields().contains(nodeType(a))) {
                // A vec3 component may be a binding. It selects within the
                // parameter's range for that component, at run time.
                value.append(compileAutomationDescriptor(a.toObject()));
            } else {
                pushDiag(JsText(u"S002"), a,
                          JsText(u"Argument out of range for '%1' in %2()").arg(def.name, call.value(JsText(u"name")).toString()));
                value.append(0);
            }
        }
        args.insert(argKey, allFinite ? JsValue(value) : defaultOrZero());
        return;
    }
    if (n != 2 && nodeType(node) == NodeKind::Color) {
        const JsArray cv = node.toObject().value(JsText(u"value")).toArray();
        JsArray value;
        for (int i = 0; i < n && i < std::ssize(cv); ++i) value.append(cv.at(i));
        args.insert(argKey, value);
        return;
    }
    pushUnusableArg(def, node, call);
    args.insert(argKey, defaultOrZero());
}

// 6.5 boolean
void Validator::resolveBooleanArg(const ParamDef& def, const JsValue& node, const JsObject& call,
                                   JsObject& args, const JsText& argKey) {
    auto defaultBool = [&]() { return isTruthy(def.defaultValue) ? true : false; };
    if (node.isUndefined()) {
        args.insert(argKey, defaultBool());
        return;
    }
    const JsText t = nodeType(node);
    if (t == NodeKind::String) {
        pushDiag(JsText(u"S001"), node, JsText(u"String literal not allowed for boolean parameter '%1'").arg(def.name));
        args.insert(argKey, defaultBool());
        return;
    }
    if (t == NodeKind::Boolean) {
        args.insert(argKey, node.toObject().value(JsText(u"value")).toBool());
        return;
    }
    if (t == NodeKind::Number) {
        const JsValue val = node.toObject().value(JsText(u"value"));
        args.insert(argKey, !val.isDouble() || val.toDouble() != 0.0);
        return;
    }
    // `() => expr`: retain the function property for raw ProgramState values.
    if (t == NodeKind::Func) {
        const JsText src = node.toObject().value(JsText(u"src")).toString();
        if (funcCompiles(src)) {
            // _ast keeps the source text for the unparser.
            Object value;
            value.set(u"fn", Value::function(src));
            value.set(u"_ast", node.raw());
            args.insert(argKey, Value(std::move(value)));
        } else {
            pushDiag(JsText(u"S001"), node,
                     JsText(u"Invalid function for '%1': '%2'").arg(def.name, funcSnippet(src)));
            args.insert(argKey, defaultBool());
        }
        return;
    }
    const JsText identName = node.toObject().value(JsText(u"name")).toString();
    // A bare state-value ident (time/frame/...) retains its fn property.
    if (t == NodeKind::Ident && stateValues().contains(identName)) {
        args.insert(argKey, JsObject{{JsText(u"fn"), Value::function(identName)}});
        return;
    }
    if (t == NodeKind::Ident) {
        pushDiag(JsText(u"S003"), node);
    } else {
        pushDiag(JsText(u"S002"), node,
                  JsText(u"Argument out of range for '%1' in %2()").arg(def.name, call.value(JsText(u"name")).toString()));
    }
    args.insert(argKey, defaultBool());
}

// 6.6 member (dedicated enum-typed param -- e.g. filter.channel,
// filter.palette, filter3d.palette3d, synth.osc2d ONLY; see file header).
// Falls back to the default, then to 0, with a diagnostic for a value that
// does not resolve.
std::optional<double> Validator::enumNumber(const JsList& path) {
    const JsValue resolved = path.isEmpty() ? JsValue(JsValue::Undefined) : resolveEnum(path);
    if (resolved.isDouble()) return resolved.toDouble();
    return std::nullopt;
}

bool Validator::isOwnChoice(const ParamDef& def, const JsText& name) {
    // Reference validator.js isOwnChoice: a bare name the parameter defines
    // itself, as an inline choice or a member of its enum, means that value
    // even where it shadows a state value such as `seed` or `a`.
    return !enum_paths::choice_value(choicesTable(def), name).is_undefined();
}

Value Validator::choicesTable(const ParamDef& def) const {
    const Object project = reg_.enums().project().raw().as_object();
    const Object standard = reg_.enums().std().raw().as_object();
    return enum_paths::parameter_choices(def.enumPath.raw(), def.choicesValue.raw(), project, standard);
}

void Validator::unknownChoice(const JsValue& node, const ParamDef& def, const JsText& code) {
    const JsText names = enum_paths::enum_alternatives(choicesTable(def));
    if (names.isEmpty()) {
        pushDiag(code, node);
        return;
    }
    const JsValue ident = extractIdentifierName(node);
    pushDiag(code, node,
              JsText(u"Unknown value '%1' for '%2'. Valid values: %3")
                  .arg(ident.isUndefined() ? JsText() : ident.toVariant(), def.name, names));
}

void Validator::resolveMemberArg(const ParamDef& def, const JsValue& node, const JsObject& call,
                                  JsObject& args, const JsText& argKey, JsList* selectedPath) {
    if (nodeType(node) == NodeKind::String) {
        pushDiag(JsText(u"S001"), node, JsText(u"String literal not allowed for member/enum parameter '%1'").arg(def.name));
        args.insert(argKey, def.defaultValue);
        return;
    }
    const JsList prefix = normalizeMemberPath(def.hasEnumPath() ? def.enumPath : JsValue(JsValue::Undefined));
    JsList path;
    JsList rawMemberPath;
    bool unusableNode = false;
    const JsText t = nodeType(node);
    if (t == NodeKind::Member) {
        // A member written in its typed slot means that choice.
        const Object project = reg_.enums().project().raw().as_object();
        const Object standard = reg_.enums().std().raw().as_object();
        const Value member = enum_paths::bare_member_name(node.raw(), def.enumPath.raw(), def.choicesValue.raw(),
                                                         project, standard);
        if (!member.is_undefined()) {
            args.insert(argKey, enum_paths::choice_value(choicesTable(def), JsText(jsv::to_string(member))));
            return;
        }
        path = normalizeMemberPath(node.toObject().value(JsText(u"path")));
        rawMemberPath = path;
    } else if (t == NodeKind::Number || t == NodeKind::Boolean) {
        const JsObject n = node.toObject();
        args.insert(argKey, t == NodeKind::Boolean ? JsValue(n.value(JsText(u"value")).toBool() ? 1 : 0)
                                                     : n.value(JsText(u"value")));
        return;
    } else if (t == NodeKind::Ident && isOwnChoice(def, node.toObject().value(JsText(u"name")).toString())) {
        args.insert(argKey, enum_paths::choice_value(choicesTable(def),
                                                     node.toObject().value(JsText(u"name")).toString()));
        return;
    } else if (t == NodeKind::Ident && stateValues().contains(node.toObject().value(JsText(u"name")).toString())) {
        // Reference member branch: `{fn: (state) => state[key]}`.
        args.insert(argKey, JsObject{{JsText(u"fn"), Value::function(node.toObject().value(JsText(u"name")).toString())}});
        return;
    } else if (t == NodeKind::Ident) {
        path = {node.toObject().value(JsText(u"name")).toString()};
    } else if (!node.isUndefined()) {
        unusableNode = true;
        pushDiag(JsText(u"S001"), node,
                 JsText(u"Invalid enum value for '%1' in %2()").arg(def.name, call.value(JsText(u"name")).toString()));
    }
    if (path.isEmpty()) path = normalizeMemberPath(def.defaultValue);

    std::optional<double> resolved = enumNumber(path);
    if (!resolved) {
        path = applyEnumPrefix(path, prefix);
        resolved = enumNumber(path);
    }
    if (resolved) {
        args.insert(argKey, *resolved);
        if (selectedPath) *selectedPath = path;
        return;
    }
    if (!node.isUndefined() && !unusableNode) {
        if (t == NodeKind::Ident) {
            unknownChoice(node, def);
        } else if (!prefix.isEmpty() && !rawMemberPath.isEmpty() && !pathStartsWith(rawMemberPath, prefix)) {
            pushDiag(JsText(u"S001"), node,
                     JsText(u"Invalid enum value for '%1': expected path starting with '%2'").arg(def.name, prefix.join(u'.')));
        } else {
            pushDiag(JsText(u"S001"), node,
                     JsText(u"Invalid enum value '%1' for '%2' in %3()")
                         .arg(rawMemberPath.join(u'.'), def.name, call.value(JsText(u"name")).toString()));
        }
    }
    args.insert(argKey, enumNumber(normalizeMemberPath(def.defaultValue)).value_or(0.0));
}

// node.name ?? node.path?.join('.') ?? node.value ?? node.type ?? 'invalid'
static JsText refNodeName(const JsValue& node) {
    const JsObject n = node.toObject();
    const auto present = [&n](const char16_t* key) {
        const JsValue v = n.value(JsText(key));
        return !v.isUndefined() && !v.isNull();
    };
    if (present(u"name")) return JsText(jsv::to_string(n.value(JsText(u"name")).raw()));
    if (n.value(JsText(u"path")).isArray()) {
        JsList segments;
        for (const JsValue& s : n.value(JsText(u"path")).toArray()) segments.append(s.toString());
        return segments.join(u'.');
    }
    if (present(u"value")) return JsText(jsv::to_string(n.value(JsText(u"value")).raw()));
    return present(u"type") ? n.value(JsText(u"type")).toString() : JsText(u"invalid");
}

// 6.7 / 6.8 volume / geometry
void Validator::resolveVolumeOrGeometryArg(const ParamDef& def, const JsValue& node, JsObject& args,
                                            const JsText& argKey, const JsText& kind) {
    const JsText label = kind == JsText(u"vol") ? JsText(u"volume") : JsText(u"geometry");
    const JsText refType = kind == JsText(u"vol") ? NodeKind::VolRef : NodeKind::GeoRef;
    // Plain concatenation (not JsText::arg with a repeated placeholder
    // number) to avoid any ambiguity: "vol0-vol7" / "geo0-geo7".
    const JsText rangeText = kind + JsText(u"0-") + kind + JsText(u"7");
    auto refObj = [&](const JsText& name) { JsObject o; o.insert(JsText(u"kind"), kind); o.insert(JsText(u"name"), name); return JsValue(o); };
    auto defaultOrNull = [&]() { return def.defaultValue.isString() ? refObj(def.defaultValue.toString()) : JsValue(JsValue::Null); };

    if (nodeType(node) == NodeKind::String) {
        pushDiag(JsText(u"S001"), node, JsText(u"String literal not allowed for %1 parameter '%2'").arg(label, def.name));
        args.insert(argKey, defaultOrNull());
        return;
    }
    JsValue value = JsValue(JsValue::Null);
    rejectValueId(node);

    if (nodeType(node) == NodeKind::Read3D && node.toObject().value(JsText(u"tex3d")).isObject()
        && node.toObject().value(JsText(u"geo")).isNull()) {
        const JsText nm = surfaceName(node.toObject().value(JsText(u"tex3d")));
        if (matchesRefPattern(nm, kind)) {
            value = refObj(nm);
        } else {
            // NOTE: this message (unlike the Ident-branch one below) has NO
            // "or none" suffix -- verified against the exact reference text
            // (shaders/src/lang/validator.js). TD's port drops the
            // interpolated name and the whole "- expected ..." suffix here
            // entirely; that does not match the live reference -- do not
            // copy it.
            pushDiag(JsText(u"S001"), node,
                      JsText(u"Invalid %1 reference '%2' in read3d() for '%3' - expected %4").arg(label, nm, def.name, rangeText));
            value = defaultOrNull();
        }
    } else if (nodeType(node) == refType) {
        value = refObj(node.toObject().value(JsText(u"name")).toString());
    } else if (nodeType(node) == NodeKind::Ident) {
        const JsText nm = node.toObject().value(JsText(u"name")).toString();
        if (nm == JsText(u"none")) {
            value = refObj(JsText(u"none"));
        } else if (matchesRefPattern(nm, kind)) {
            value = refObj(nm);
        } else {
            pushDiag(JsText(u"S001"), node,
                      JsText(u"Invalid %1 reference '%2' for '%3' - expected %4 or none").arg(label, nm, def.name, rangeText));
            value = defaultOrNull();
        }
    } else if (!node.isUndefined()) {
        pushDiag(JsText(u"S001"), node,
                 JsText(u"Invalid %1 reference '%2' for '%3' - expected %4 or none")
                     .arg(label, refNodeName(node), def.name, rangeText));
        value = defaultOrNull();
    } else {
        value = defaultOrNull();
    }
    args.insert(argKey, value);
}

// 6.9 string (STRICT allowlist)
void Validator::resolveStringArg(const ParamDef& def, const JsValue& node, const JsText& opName,
                                  const JsObject& original, JsObject& args, const JsText& argKey) {
    const int dot = opName.lastIndexOf(u'.');
    const JsText funcName = dot >= 0 ? JsText(opName.mid(dot + 1)) : opName;
    const JsText allowlistKey = funcName + u'.' + def.name;
    if (!allowedStringParams().contains(allowlistKey)) {
        pushDiag(JsText(u"S001"), !node.isUndefined() ? node : JsValue(original),
                  JsText(u"String parameter '%1' on effect '%2' is NOT in the allowed string params list. "
                                 "String params are strictly controlled - use enums or choices instead.")
                      .arg(def.name, funcName));
        args.insert(argKey, def.defaultValue);
        return;
    }
    if (nodeType(node) == NodeKind::String) {
        args.insert(argKey, node.toObject().value(JsText(u"value")));
        return;
    }
    if (def.hasChoices() && (nodeType(node) == NodeKind::Ident || nodeType(node) == NodeKind::Member)) {
        const Object project = reg_.enums().project().raw().as_object();
        const Object standard = reg_.enums().std().raw().as_object();
        const Value bare = nodeType(node) == NodeKind::Ident
            ? node.toObject().value(JsText(u"name")).raw()
            : enum_paths::bare_member_name(node.raw(), def.enumPath.raw(), def.choicesValue.raw(),
                                           project, standard);
        const Value value = enum_paths::choice_value(choicesTable(def),
                                                     bare.is_undefined() ? JsText() : JsText(jsv::to_string(bare)));
        if (!value.is_string()) {
            unknownChoice(node, def, JsText(u"S001"));
            args.insert(argKey, def.defaultValue);
        } else {
            args.insert(argKey, value);
        }
        return;
    }
    if (!node.isUndefined()) {
        pushDiag(JsText(u"S001"), node,
                  JsText(u"String parameter '%1' requires a quoted string literal, got %2").arg(def.name, nodeType(node)));
        args.insert(argKey, def.defaultValue);
        return;
    }
    args.insert(argKey, def.defaultValue);
}

// 6.10 numeric (the catch-all: int/float/palette/mat3/...)
void Validator::resolveNumericArg(const ParamDef& def, const JsValue& node, const JsObject& call,
                                   const OpSpec& spec, JsObject& args, const JsText& argKey, double callSeed) {
    auto numericDefault = [&]() {
        if (def.hasDefaultFrom()) {
            JsText refKey = def.defaultFromString();
            for (const ParamDef& d : spec.args) {
                if (d.name == def.defaultFromString()) {
                    refKey = d.name;
                    break;
                }
            }
            if (args.contains(refKey)) return args.value(refKey);
            return def.defaultValue;
        }
        return def.defaultValue;
    };

    if (node.isUndefined()) {
        args.insert(argKey, numericDefault());
        return;
    }
    const JsText t = nodeType(node);
    if (t == NodeKind::String) {
        pushDiag(JsText(u"S001"), node,
                  JsText(u"String literal not allowed for numeric parameter '%1' - strings are only valid "
                                 "for type: \"string\" parameters")
                      .arg(def.name));
        args.insert(argKey, def.defaultValue);
        return;
    }
    auto applyDiscreteInt = [&](double rawVal, JsValue& outVal, bool fromNull = false) -> bool {
        const JsText rawText = fromNull ? JsText(u"null") : js::numberToString(rawVal);
        const DiscreteIntResult coerced = coerceDiscreteInt(rawVal, def.minValue.raw(), def.maxValue.raw());
        if (!coerced.ok) {
            const JsText detail = coerced.nonFinite
                ? JsText(u"Integer parameter '%1' in %2() requires a finite number (got %3)")
                      .arg(def.name, call.value(JsText(u"name")).toString(), rawText)
                : JsText(u"Integer parameter '%1' in %2() must round to an exact integer within |value| < 16777216 (got %3)")
                      .arg(def.name, call.value(JsText(u"name")).toString(), js::numberToString(rawVal));
            pushDiag(JsText(u"S016"), node, detail);
            outVal = def.defaultValue;
            return false;
        }
        if (coerced.outOfRange) {
            pushDiag(JsText(u"S002"), node,
                     JsText(u"Argument out of range for '%1' in %2() (got %3, clamped to %4)")
                         .arg(def.name, call.value(JsText(u"name")).toString(),
                              js::numberToString(coerced.rounded), js::numberToString(coerced.value)));
        }
        outVal = JsValue(coerced.value);
        return true;
    };

    const bool isInt = def.type == JsText(u"int");
    const auto discreteInt = [&](double rawVal) {
        JsValue out;
        applyDiscreteInt(rawVal, out);
        return out;
    };

    if (t == NodeKind::Number || t == NodeKind::Boolean) {
        const JsObject n = node.toObject();
        const JsValue raw = n.value(JsText(u"value"));
        const JsValue value = (t == NodeKind::Boolean) ? JsValue(raw.toBool() ? 1.0 : 0.0) : raw;
        if (isInt) {
            JsValue coercedVal;
            const double rawNum = value.isDouble() ? value.toDouble() : std::numeric_limits<double>::quiet_NaN();
            const bool ok = applyDiscreteInt(rawNum, coercedVal, value.isNull());
            if (ok && n.contains(JsText(u"_varRef"))) {
                JsObject wrapped;
                wrapped.insert(JsText(u"_varRef"), n.value(JsText(u"_varRef")));
                wrapped.insert(JsText(u"value"), coercedVal);
                args.insert(argKey, wrapped);
            } else {
                args.insert(argKey, coercedVal);
            }
            return;
        }
        JsValue clamped = def.defaultValue;
        if (t == NodeKind::Boolean || finiteArg(def, node, call)) {
            const double v = clampValue(value.toDouble(), def.minValue, def.maxValue);
            if (v != value.toDouble()) {
                pushDiag(JsText(u"S002"), node,
                          JsText(u"Argument out of range for '%1' in %2() (got %3, clamped to %4)")
                              .arg(def.name, call.value(JsText(u"name")).toString(),
                                   js::numberToString(value.toDouble()), js::numberToString(v)));
            }
            clamped = v;
        }
        if (n.contains(JsText(u"_varRef"))) {
            JsObject wrapped;
            wrapped.insert(JsText(u"_varRef"), n.value(JsText(u"_varRef")));
            wrapped.insert(JsText(u"value"), clamped);
            args.insert(argKey, wrapped);
        } else {
            args.insert(argKey, clamped);
        }
        return;
    }
    // `() => expr`: keep the function and both bounds in the raw value.
    if (t == NodeKind::Func) {
        const JsText src = node.toObject().value(JsText(u"src")).toString();
        if (funcCompiles(src)) {
            // _ast keeps the source text for the unparser.
            Object value;
            value.set(u"fn", Value::function(src));
            if (isInt) value.define_hidden(kIntegerCallSeed, Value(callSeed));
            value.set(u"min", def.minValue.raw());
            value.set(u"max", def.maxValue.raw());
            value.set(u"_ast", node.raw());
            args.insert(argKey, Value(std::move(value)));
        } else {
            pushDiag(JsText(u"S001"), node,
                     JsText(u"Invalid function for '%1': '%2'").arg(def.name, funcSnippet(src)));
            args.insert(argKey, def.defaultValue);
        }
        return;
    }
    if (automationFields().contains(t)) {
        args.insert(argKey, compileAutomationDescriptor(node.toObject()));
        return;
    }
    if (t == NodeKind::Member) {
        const Object project = reg_.enums().project().raw().as_object();
        const Object standard = reg_.enums().std().raw().as_object();
        const Value member = enum_paths::bare_member_name(node.raw(), def.enumPath.raw(), def.choicesValue.raw(),
                                                         project, standard);
        const JsValue cur = member.is_undefined()
            ? resolveEnum(normalizeMemberPath(node.toObject().value(JsText(u"path"))))
            : JsValue(enum_paths::choice_value(choicesTable(def), JsText(jsv::to_string(member))));
        if (cur.isDouble() || cur.isBool()) {
            const double num = cur.isBool() ? (cur.toBool() ? 1.0 : 0.0) : cur.toDouble();
            if (isInt) {
                args.insert(argKey, discreteInt(num));
                return;
            }
            const double v = clampValue(num, def.minValue, def.maxValue);
            if (v != num) {
                pushDiag(JsText(u"S002"), node,
                          JsText(u"Argument out of range for '%1' in %2() (got %3, clamped to %4)")
                              .arg(def.name, call.value(JsText(u"name")).toString(), js::numberToString(num),
                                   js::numberToString(v)));
            }
            args.insert(argKey, v);
        } else {
            JsList segs;
            const JsValue pathVal = node.toObject().value(JsText(u"path"));
            JsText pathText;
            if (pathVal.isArray()) {
                for (const JsValue& s : pathVal.toArray()) segs.append(s.toString());
                pathText = segs.join(u'.');
            }
            if (pathText.isEmpty()) pathText = isTruthy(node.toObject().value(JsText(u"name")))
                                                    ? node.toObject().value(JsText(u"name")).toString()
                                                    : JsText(u"unknown");
            pushDiag(JsText(u"S001"), node, JsText(u"Cannot resolve enum value for '%1': '%2'").arg(def.name, pathText));
            args.insert(argKey, def.defaultValue);
        }
        return;
    }
    const JsText identName = node.toObject().value(JsText(u"name")).toString();
    // A bare state-value ident retains its fn, bounds and AST.
    if (t == NodeKind::Ident && stateValues().contains(identName) && !isOwnChoice(def, identName)) {
        Object value;
        value.set(u"fn", Value::function(identName));
        if (isInt) value.define_hidden(kIntegerCallSeed, Value(callSeed));
        value.set(u"min", def.minValue.raw());
        value.set(u"max", def.maxValue.raw());
        value.set(u"_ast", node.raw());
        args.insert(argKey, Value(std::move(value)));
        return;
    }
    if (t == NodeKind::Ident && (def.hasEnumPath() || def.hasChoices())) {
        const JsValue resolved = JsValue(enum_paths::choice_value(choicesTable(def), identName));
        if (resolved.isDouble()) {
            args.insert(argKey, isInt ? discreteInt(resolved.toDouble())
                                      : JsValue(clampValue(resolved.toDouble(), def.minValue, def.maxValue)));
        } else {
            unknownChoice(node, def);
            args.insert(argKey, def.defaultValue);
        }
        return;
    }
    if (t == NodeKind::Ident) {
        pushDiag(JsText(u"S003"), node);
    } else {
        pushDiag(JsText(u"S002"), node,
                  JsText(u"Argument out of range for '%1' in %2()").arg(def.name, call.value(JsText(u"name")).toString()));
    }
    args.insert(argKey, numericDefault());
}

JsValue Validator::resolveAutomationEnum(const JsValue& nodeVal, const JsText& enumName,
                                             const JsValue& fallback, const JsSet<int>& validValues,
                                             const JsText& descriptorName, const JsText& fieldName) {
    JsValue resolved(JsValue::Undefined);
    const JsObject node = nodeVal.toObject();
    const JsText type = nodeType(nodeVal);
    const Object standard = reg_.enums().std().raw().as_object();
    if (type == NodeKind::Number) {
        resolved = node.value(JsText(u"value"));
    } else if (type == NodeKind::Member) {
        const Value member = enum_paths::bare_member_name(nodeVal.raw(), Value(enumName), Value(),
                                                        standard, standard);
        resolved = member.is_undefined()
            ? resolveEnum(normalizeMemberPath(node.value(JsText(u"path"))))
            : JsValue(enum_paths::choice_value(standard.find(enumName) ? *standard.find(enumName) : Value(),
                                               JsText(jsv::to_string(member))));
    } else if (type == NodeKind::Ident) {
        resolved = JsValue(enum_paths::choice_value(standard.find(enumName) ? *standard.find(enumName) : Value(),
                                                   node.value(JsText(u"name")).toString()));
    }
    if (resolved.isObject() && nodeType(resolved) == NodeKind::Number) {
        resolved = resolved.toObject().value(JsText(u"value"));
    }
    if (resolved.isDouble()) {
        const double value = resolved.toDouble();
        if (std::isfinite(value) && std::floor(value) == value && validValues.contains(static_cast<int>(value))) {
            return value;
        }
    }

    if (type == NodeKind::String) {
        pushDiag(JsText(u"S001"), nodeVal,
                 JsText(u"String literal not allowed for %1() %2").arg(descriptorName, fieldName));
    } else {
        JsText message = JsText(u"%1() %2 must resolve to a supported enum value")
                              .arg(descriptorName, fieldName);
        if (descriptorName == JsText(u"audio") && fieldName == JsText(u"band")) {
            const JsText got = resolved.isUndefined() ? JsText(u"undefined")
                                                       : (resolved.isDouble() ? js::numberToString(resolved.toDouble())
                                                                              : resolved.toVariant().toString());
            message = JsText(u"audio() band must resolve to an integer from 0 to 4 (got %1)").arg(got);
        }
        if (type == NodeKind::Ident) {
            const Value table = standard.find(enumName) ? *standard.find(enumName) : Value();
            pushDiag(JsText(u"S002"), nodeVal,
                     message + JsText(u": '%1'. Valid values: %2")
                                   .arg(node.value(JsText(u"name")).toString(),
                                        enum_paths::enum_alternatives(table)));
        } else {
            pushDiag(JsText(u"S002"), nodeVal, message);
        }
    }
    return fallback;
}

JsValue Validator::resolveAutomationString(const JsValue& nodeVal, const JsText& descriptorName,
                                               const JsText& fieldName) {
    if (nodeVal.isUndefined() || nodeVal.isNull()) return JsValue(JsValue::Undefined);
    const JsText allowlistKey = descriptorName + u'.' + fieldName;
    if (!allowedStringParams().contains(allowlistKey)) {
        pushDiag(JsText(u"S001"), nodeVal,
                 JsText(u"String parameter '%1' is not allowlisted").arg(allowlistKey));
        return JsValue(JsValue::Undefined);
    }
    const JsObject node = nodeVal.toObject();
    if (nodeType(nodeVal) != NodeKind::String) {
        pushDiag(JsText(u"S001"), nodeVal,
                 JsText(u"%1() %2 requires a quoted string").arg(descriptorName, fieldName));
        return JsValue(JsValue::Undefined);
    }
    const JsText raw = node.value(JsText(u"value")).toString();
    if (raw.isEmpty()) {
        pushDiag(JsText(u"S001"), nodeVal,
                 JsText(u"%1() %2 must not be empty").arg(descriptorName, fieldName));
        return JsValue(JsValue::Undefined);
    }
    return decodeJsonStringLiteralContent(raw);
}

JsValue Validator::resolveAutomationNumber(const JsValue& nodeVal, const JsText& descriptorName,
                                               const JsText& fieldName, const JsValue& fallback,
                                               AutomationNumberOptions options, int depth) {
    if (nodeVal.isUndefined() || nodeVal.isNull()) return fallback;
    auto reject = [&](const JsText& code, const JsText& message) {
        if (options.invalid) *options.invalid = true;
        pushDiag(code, nodeVal, message);
        return fallback;
    };

    const JsObject node = nodeVal.toObject();
    const JsText type = nodeType(nodeVal);
    JsValue resolved(JsValue::Undefined);
    if (type == NodeKind::Number) {
        resolved = node.value(JsText(u"value"));
    } else if (options.allowBoolean && type == NodeKind::Boolean) {
        resolved = node.value(JsText(u"value")).toBool() ? 1.0 : 0.0;
    } else if (type == NodeKind::Member && options.allowMember) {
        resolved = resolveEnum(normalizeMemberPath(node.value(JsText(u"path"))));
        if (resolved.isObject() && nodeType(resolved) == NodeKind::Number) {
            resolved = resolved.toObject().value(JsText(u"value"));
        }
    } else if (automationFields().contains(type) && options.allowAutomation) {
        const JsValue compiled = compileAutomationDescriptor(node, depth + 1);
        if (compiled.isObject() && compiled.toObject().value(JsText(u"_invalid")).toBool(false)
            && options.invalid) {
            *options.invalid = true;
        }
        return compiled;
    } else if (type == NodeKind::String) {
        return reject(JsText(u"S001"),
                      JsText(u"String literal not allowed for %1() %2").arg(descriptorName, fieldName));
    } else if (type == NodeKind::Ident) {
        return reject(JsText(u"S003"),
                      JsText(u"Undefined automation source '%1' for %2() %3")
                          .arg(node.value(JsText(u"name")).toString(), descriptorName, fieldName));
    } else {
        return reject(JsText(u"S002"),
                      JsText(u"%1() %2 must be a number%3")
                          .arg(descriptorName, fieldName,
                               options.allowAutomation ? JsText(u" or automation source") : JsText()));
    }

    if (!resolved.isDouble() || !std::isfinite(resolved.toDouble())) {
        return reject(JsText(u"S002"),
                      JsText(u"%1() %2 must resolve to a finite number").arg(descriptorName, fieldName));
    }
    double value = resolved.toDouble();
    if (options.integer && std::floor(value) != value) {
        return reject(JsText(u"S002"), JsText(u"%1() %2 must be an integer").arg(descriptorName, fieldName));
    }
    if (options.minimum && value < *options.minimum) {
        return reject(JsText(u"S002"), JsText(u"%1() %2 must be at least %3 (got %4)")
            .arg(descriptorName, fieldName, js::numberToString(*options.minimum), js::numberToString(value)));
    }
    if (options.maximum && value > *options.maximum) {
        return reject(JsText(u"S002"), JsText(u"%1() %2 must be at most %3 (got %4)")
            .arg(descriptorName, fieldName, js::numberToString(*options.maximum), js::numberToString(value)));
    }
    if (options.clamp01) value = std::clamp(value, 0.0, 1.0);
    return value;
}

JsValue Validator::compileAutomationDescriptor(const JsObject& node, int depth) {
    if (depth > kMaxAutomationDepth) {
        pushDiag(JsText(u"S001"), node,
                 JsText(u"Automation nesting exceeds the maximum depth of %1").arg(kMaxAutomationDepth));
        return 0.0;
    }

    const JsText type = node.value(JsText(u"type")).toString();
    if (type == NodeKind::Oscillator) {
        AutomationNumberOptions nestedUnit;
        nestedUnit.allowBoolean = true;
        nestedUnit.allowAutomation = true;
        nestedUnit.clamp01 = true;
        AutomationNumberOptions nestedNumber;
        nestedNumber.allowBoolean = true;
        nestedNumber.allowAutomation = true;

        JsObject value;
        value.insert(JsText(u"type"), NodeKind::Oscillator);
        value.insert(JsText(u"oscType"), resolveAutomationEnum(
            node.value(JsText(u"oscType")), JsText(u"oscKind"), 0.0,
            {0, 1, 2, 3, 4, 5, 6}, JsText(u"osc"), JsText(u"type")));
        value.insert(JsText(u"min"), resolveAutomationNumber(
            node.value(JsText(u"min")), JsText(u"osc"), JsText(u"min"), 0.0, nestedUnit, depth));
        value.insert(JsText(u"max"), resolveAutomationNumber(
            node.value(JsText(u"max")), JsText(u"osc"), JsText(u"max"), 1.0, nestedUnit, depth));
        value.insert(JsText(u"speed"), resolveAutomationNumber(
            node.value(JsText(u"speed")), JsText(u"osc"), JsText(u"speed"), 1.0, nestedNumber, depth));
        value.insert(JsText(u"offset"), resolveAutomationNumber(
            node.value(JsText(u"offset")), JsText(u"osc"), JsText(u"offset"), 0.0, nestedNumber, depth));
        value.insert(JsText(u"seed"), resolveAutomationNumber(
            node.value(JsText(u"seed")), JsText(u"osc"), JsText(u"seed"), 1.0, nestedNumber, depth));
        value.insert(JsText(u"_ast"), completeAutomationAst(node.raw()));
        if (node.contains(JsText(u"_varRef"))) value.insert(JsText(u"_varRef"), node.value(JsText(u"_varRef")));
        return value;
    }

    if (type == NodeKind::Midi) {
        const auto undefined = JsValue(JsValue::Undefined);
        const auto mode = resolveAutomationEnum(node.value(JsText(u"mode")), JsText(u"midiMode"), 4.0,
            {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, JsText(u"midi"), JsText(u"mode"));
        const bool hasZone = !node.value(JsText(u"zone")).isUndefined();
        const auto zone = hasZone ? resolveAutomationEnum(node.value(JsText(u"zone")), JsText(u"midiZone"), undefined,
            {0, 1}, JsText(u"midi"), JsText(u"zone")) : undefined;
        bool invalidSelection = hasZone && (zone.isUndefined() || !node.value(JsText(u"channel")).isUndefined());
        bool invalidChannel = false;
        bool invalidCc = false;
        auto selectorOptions = [](double minimum, double maximum, bool* invalid) {
            AutomationNumberOptions options;
            options.integer = true; options.allowMember = false;
            options.minimum = minimum; options.maximum = maximum; options.invalid = invalid;
            return options;
        };
        auto members = undefined;
        if (!node.value(JsText(u"members")).isUndefined()) {
            members = resolveAutomationNumber(node.value(JsText(u"members")), JsText(u"midi"), JsText(u"members"), undefined,
                selectorOptions(1, 15, &invalidSelection), depth);
            if (!hasZone) invalidSelection = true;
        }
        const auto channel = hasZone ? undefined : resolveAutomationNumber(node.value(JsText(u"channel")), JsText(u"midi"), JsText(u"channel"), 1.0,
            selectorOptions(1, 16, &invalidChannel), depth);
        auto cc = undefined;
        if (!node.value(JsText(u"cc")).isUndefined() || mode.toInt() == 5 || mode.toInt() == 6) {
            cc = resolveAutomationNumber(node.value(JsText(u"cc")), JsText(u"midi"), JsText(u"cc"), 1.0,
                selectorOptions(0, mode.toInt() == 6 ? 31 : 127, &invalidCc), depth);
        }
        auto nrpn = undefined;
        if (!node.value(JsText(u"nrpn")).isUndefined() || mode.toInt() == 7) {
            if (node.value(JsText(u"nrpn")).isUndefined()) {
                pushDiag(JsText(u"S002"), node, JsText(u"midi() nrpn mode requires a parameter number"));
                invalidSelection = true;
            }
            nrpn = resolveAutomationNumber(node.value(JsText(u"nrpn")), JsText(u"midi"), JsText(u"nrpn"), undefined,
                selectorOptions(0, 16382, &invalidSelection), depth);
        }
        AutomationNumberOptions nestedUnit;
        nestedUnit.allowBoolean = true; nestedUnit.allowAutomation = true; nestedUnit.clamp01 = true;
        AutomationNumberOptions nestedSensitivity;
        nestedSensitivity.allowBoolean = true; nestedSensitivity.allowAutomation = true;
        const JsValue minimum = resolveAutomationNumber(
            node.value(JsText(u"min")), JsText(u"midi"), JsText(u"min"), 0.0, nestedUnit, depth);
        const JsValue maximum = resolveAutomationNumber(
            node.value(JsText(u"max")), JsText(u"midi"), JsText(u"max"), 1.0, nestedUnit, depth);
        const JsValue sensitivity = resolveAutomationNumber(
            node.value(JsText(u"sensitivity")), JsText(u"midi"), JsText(u"sensitivity"), 1.0,
            nestedSensitivity, depth);
        Object value;
        value.set(u"type", NodeKind::Midi);
        value.set(u"channel", channel.raw());
        value.set(u"mode", mode.raw());
        if (!cc.isUndefined()) value.set(u"cc", cc.raw());
        if (!nrpn.isUndefined()) value.set(u"nrpn", nrpn.raw());
        if (hasZone) value.set(u"zone", zone.raw());
        if (!node.value(JsText(u"members")).isUndefined()) value.set(u"members", members.raw());
        if (invalidSelection || invalidChannel || invalidCc) value.set(u"_invalid", true);
        value.set(u"min", minimum.raw());
        value.set(u"max", maximum.raw());
        value.set(u"sensitivity", sensitivity.raw());
        value.set(u"name", resolveAutomationString(node.value(JsText(u"name")), JsText(u"midi"), JsText(u"name")).raw());
        value.set(u"id", resolveAutomationString(node.value(JsText(u"id")), JsText(u"midi"), JsText(u"id")).raw());
        value.set(u"_ast", completeAutomationAst(node.raw()));
        if (node.contains(JsText(u"_varRef"))) value.set(u"_varRef", node.value(JsText(u"_varRef")).raw());
        return Value(std::move(value));
    }

    if (type == NodeKind::Audio) {
        const JsValue band = resolveAutomationEnum(
            node.value(JsText(u"band")), JsText(u"audioBand"), JsValue(JsValue::Undefined),
            {0, 1, 2, 3, 4}, JsText(u"audio"), JsText(u"band"));
        bool invalidMin = false;
        bool invalidMax = false;
        AutomationNumberOptions minOptions;
        minOptions.allowAutomation = true;
        minOptions.allowMember = false;
        minOptions.clamp01 = true;
        minOptions.invalid = &invalidMin;
        AutomationNumberOptions maxOptions = minOptions;
        maxOptions.invalid = &invalidMax;
        const JsValue minimum = resolveAutomationNumber(
            node.value(JsText(u"min")), JsText(u"audio"), JsText(u"min"), 0.0, minOptions, depth);
        const JsValue maximum = resolveAutomationNumber(
            node.value(JsText(u"max")), JsText(u"audio"), JsText(u"max"), 1.0, maxOptions, depth);

        JsValue channel(JsValue::Undefined);
        bool validChannel = true;
        if (!node.value(JsText(u"channel")).isUndefined()) {
            const JsValue channelNode = node.value(JsText(u"channel"));
            const JsValue raw = channelNode.toObject().value(JsText(u"value"));
            if (nodeType(channelNode) == NodeKind::Number && raw.isDouble()
                && std::floor(raw.toDouble()) == raw.toDouble() && raw.toDouble() >= 1.0 && raw.toDouble() <= 32.0) {
                channel = raw;
            } else {
                validChannel = false;
                if (nodeType(channelNode) == NodeKind::String) {
                    pushDiag(JsText(u"S001"), channelNode,
                             JsText(u"String literal not allowed for audio() channel"));
                } else {
                    JsText got = nodeType(channelNode);
                    if (raw.isDouble()) got = js::numberToString(raw.toDouble());
                    else if (raw.isBool()) got = raw.toBool() ? JsText(u"true") : JsText(u"false");
                    else if (raw.isArray() || raw.isObject()) got = raw.toVariant();
                    else if (channelNode.toObject().value(JsText(u"name")).isString()) {
                        got = channelNode.toObject().value(JsText(u"name")).toString();
                    }
                    pushDiag(JsText(u"S002"), channelNode,
                             JsText(u"audio() channel must be a positive integer from 1 to 32 (got %1)").arg(got));
                }
            }
        }
        const JsValue name = resolveAutomationString(
            node.value(JsText(u"name")), JsText(u"audio"), JsText(u"name"));
        const JsValue id = resolveAutomationString(
            node.value(JsText(u"id")), JsText(u"audio"), JsText(u"id"));
        const bool validName = node.value(JsText(u"name")).isUndefined() || !name.isUndefined();
        const bool validId = node.value(JsText(u"id")).isUndefined() || !id.isUndefined();

        Object value;
        value.set(u"type", NodeKind::Audio);
        value.set(u"band", band.raw());
        value.set(u"min", minimum.raw());
        value.set(u"max", maximum.raw());
        value.set(u"channel", channel.raw());
        value.set(u"name", name.raw());
        value.set(u"id", id.raw());
        value.set(u"_invalid", band.isUndefined() || invalidMin || invalidMax
                                                 || !validName || !validId || !validChannel);
        value.set(u"_ast", completeAutomationAst(node.raw()));
        if (node.contains(JsText(u"_varRef"))) value.set(u"_varRef", node.value(JsText(u"_varRef")).raw());
        return Value(std::move(value));
    }

    return 0.0;
}

// ---------------------------------------------------------------- entry point

// The result with the changes the reference makes in the parser's own nodes:
// a call's deprecated keywords renamed, and its enum paths completed.
Value Validator::applyNodeEdits(const Value& value) const {
    if (renamedKwargs_.empty() && memberPaths_.empty()) return value;
    if (value.is_array()) {
        Array out;
        for (const Value& item : value.as_array()) out.push_back(applyNodeEdits(item));
        return Value(std::move(out));
    }
    if (!value.is_object()) return value;
    const std::optional<size_t> identity = nodeIdentity(value);
    const auto renamed = identity ? renamedKwargs_.find(*identity) : renamedKwargs_.end();
    const Object& source = renamed == renamedKwargs_.end() ? value.as_object() : renamed->second.as_object();
    Object out;
    for (const JsString& key : source.keys()) out.set(key, applyNodeEdits(*source.find(key)));
    for (const JsString& key : source.hidden_keys()) out.define_hidden(key, applyNodeEdits(*source.find(key)));
    if (identity) {
        const auto path = memberPaths_.find(*identity);
        if (path != memberPaths_.end()) out.set(u"path", path->second.raw());
    }
    return Value(std::move(out));
}

// The random lets, for pinning. A step's hidden `letBindings` gives the index
// here of each random let it can read, and a binding's `scope` those of the
// random lets its value can read.
JsArray Validator::letBindingTable() const {
    JsArray out;
    for (const LetBinding& binding : letBindings_) {
        out.append(JsObject{
            {u"decl", binding.decl},
            {u"written", binding.written},
            {u"drawn", binding.drawn},
            {u"useKey", binding.useKey},
            {u"scope", scopeObject(binding.scope)},
        });
    }
    return out;
}

JsObject Validator::run(const JsObject& input) {
    const JsObject ast(assignNodeIdentities(input.raw(), lastIdentity_));
    const JsValue shadersVal = ast.value(u"shaders");
    JsText shadersVersion;
    if (shadersVal.isObject() && shadersVal.toObject().value(kValueKey).isString()) {
        shadersVersion = shadersVal.toObject().value(kValueKey).toString();
    } else if (shadersVal.isString()) {
        shadersVersion = shadersVal.toString();
    }
    isLegacy1x_ = isLegacy1xShadersVersion(shadersVersion);
    const JsValue renderVal = ast.value(u"render");
    const JsValue render = renderVal.isObject() ? renderVal.toObject().value(kNameKey) : JsValue(JsValue::Null);

    const JsValue nsMeta = ast.value(kNamespaceKey);
    if (nsMeta.isObject() && nsMeta.toObject().value(u"searchOrder").isArray()) {
        for (const JsValue& v : nsMeta.toObject().value(u"searchOrder").toArray()) {
            programSearchOrder_.append(v.toString());
        }
    }
    if (programSearchOrder_.isEmpty()) {
        // Dead in practice: libnoisemaker::parse (T8) already guarantees a non-empty
        // search directive, mirroring the reference's OWN parser.js
        // enforcement (identical message text) -- this validator-level
        // check exists only for callers that hand-build an AST bypassing
        // the parser (e.g. unit tests exercising this function directly).
        throw std::runtime_error(
            "Missing required 'search' directive. Every program must start with 'search <namespace>, ...' "
            "to specify namespace search order.");
    }

    const JsValue seed = ast.value(u"seed");
    hasSeedDirective_ = isTruthy(seed);
    programSeed_ = seed.toObject().value(kValueKey).toDouble();
    draws_ = hasSeedDirective_;

    const JsValue partsVal = ast.value(u"parts");
    for (const JsValue& declVal : partsVal.toArray()) {
        const JsObject decl = declVal.toObject();
        const JsText name = decl.value(kNameKey).toString();
        if (!partDecls_.emplace(name, decl).second) {
            pushDiag(u"S012", declVal, JsText(u"part '%1' is declared twice").arg(name));
        } else {
            partNames_.append(name);
        }
        for (const JsValue& item : decl.value(u"body").toArray()) {
            // `_` names are meta keywords on a use, so a part's lets cannot
            // take them.
            const JsText let = item.toObject().value(kNameKey).toString();
            if (nodeType(item) == NodeKind::VarAssign && let.startsWith(u"_")) {
                pushDiag(u"S012", declVal, JsText(u"part '%1': a let name may not start with '_': '%2'").arg(name, let));
            }
        }
    }

    // Top-level lets are declared in statement order: a chain sees only
    // the lets written before it. Each let knows the number of plans
    // written before it as its hidden planIndex.
    const JsValue varsVal = ast.value(u"vars");
    const JsArray topLevelVars = varsVal.toArray();
    size_t nextVar = 0;
    auto declareVarsBefore = [&](double planIndex) {
        while (nextVar < topLevelVars.size()
               && topLevelVars[nextVar].toObject().value(u"planIndex").toDouble() <= planIndex) {
            declareVar(topLevelVars[nextVar++].toObject());
        }
        pendingLets_.clear();
        for (size_t i = nextVar; i < topLevelVars.size(); ++i) {
            if (topLevelVars[i].isObject()) pendingLets_.insert(topLevelVars[i].toObject().value(kNameKey).toString());
        }
    };

    collectAuthoredIds(ast.value(u"plans"), namingBody_.authored);
    collectAuthoredIds(varsVal, namingBody_.authored);

    JsArray plans;
    const JsArray statements = ast.value(u"plans").toArray();
    for (size_t index = 0; index < statements.size(); ++index) {
        statementIndex_ = static_cast<double>(index);
        declareVarsBefore(statementIndex_);
        const JsValue compiled = compileStmt(statements[index].toObject());
        if (!compiled.isUndefined()) plans.append(compiled);
    }
    declareVarsBefore(std::numeric_limits<double>::infinity());
    plans = settleElementIds(plans);

    JsObject result;
    const auto edited = [this](const JsValue& value) { return JsValue(applyNodeEdits(value.raw())); };
    const JsValue compiledPlans = edited(plans);
    result.insert(JsText(u"plans"), compiledPlans);
    result.insert(JsText(u"diagnostics"), diagnostics_);
    result.insert(JsText(u"render"), render);
    result.insert(JsText(u"vars"), varsVal.isArray() ? edited(varsVal) : JsValue(JsArray()));
    JsArray searchNamespaces;
    for (const JsText& ns : programSearchOrder_) searchNamespaces.append(ns);
    result.insert(JsText(u"searchNamespaces"), searchNamespaces);
    if (hasSeedDirective_) result.insert(JsText(u"seed"), programSeed_);
    result.insert(JsText(u"gamut"), ast.value(u"gamut").toObject().value(kValueKey));
    result.insert(JsText(u"migration"), ast.value(u"migration").toObject().value(kValueKey));
    if (!shadersVersion.isEmpty()) result.insert(JsText(u"shaders"), shadersVersion);
    if (partsVal.isArray()) result.insert(JsText(u"parts"), edited(partsVal));
    // Recorded only for a program that draws, so the compiled output of every
    // other program is unchanged.
    if (draws_) result.insert(JsText(u"draws"), true);
    result.insert(JsText(u"trailingComments"), ast.value(u"trailingComments"));

    // What the unparser and the seed edits read. Hidden, so the compiled
    // output is unchanged.
    result.define_hidden(JsText(u"letSources"), edited(letSources_));
    result.define_hidden(JsText(u"letBindingTable"), edited(letBindingTable()));
    result.define_hidden(JsText(u"compileDecisions"), compileDecisions_);
    const JsValue directiveComments = ast.value(u"directiveComments");
    if (isTruthy(directiveComments)) result.define_hidden(JsText(u"directiveComments"), directiveComments);
    const JsValue renderComments = renderVal.toObject().value(u"leadingComments");
    if (!renderComments.toArray().isEmpty()) result.define_hidden(JsText(u"renderComments"), renderComments);
    // The plans in source order, for the statement-order unparser.
    result.define_hidden(JsText(u"planOrder"), compiledPlans);
    return result;
}

} // namespace

std::optional<std::size_t> nodeIdentity(const Value& node) {
    const Value* id = node.is_object() ? node.as_object().find(nodeIdentityKey) : nullptr;
    return id && id->is_number() ? std::optional<std::size_t>(static_cast<std::size_t>(id->as_number())) : std::nullopt;
}

JsObject validate(const JsObject& ast, const EffectRegistry& registry) {
    Validator v(registry);
    return v.run(ast);
}

Value validate(const Value& ast, const EffectRegistry& registry) {
    if (!ast.is_object()) {
        Object diagnostic;
        diagnostic.set(u"code", Value(JsString(u"S001")));
        diagnostic.set(u"message", Value(JsString(u"Invalid AST: expected an object")));
        diagnostic.set(u"severity", diagSeverity(u"S001"));
        diagnostic.set(u"nodeId", Value());
        Object result;
        result.set(u"plans", Array{});
        result.set(u"diagnostics", Array{Value(std::move(diagnostic))});
        result.set(u"render", Value::null());
        result.set(u"vars", Array{});
        result.set(u"searchNamespaces", Array{});
        for (const char16_t* key : {u"letBindingTable", u"compileDecisions", u"planOrder"}) {
            result.define_hidden(key, Array{});
        }
        result.define_hidden(u"letSources", Value(Object{}));
        return Value(std::move(result));
    }
    return validate(JsObject(ast), registry).raw();
}

} // namespace libnoisemaker
