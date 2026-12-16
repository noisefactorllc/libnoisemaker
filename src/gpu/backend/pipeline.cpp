#include "gpu/backend/pipeline.h"

#include "gpu/backend/automation.h"
#include "gpu/backend/default_view.h"
#include "core/js/js_syntax.h"
#include "core/lang/discrete_int.h"
#include "core/lang/shaders_pragma.h"

#include "core/catalog/catalog.h"
#include "core/edit/program_state/host.h"
#include "core/edit/program_state/palette.h"
#include "core/edit/jsv.h"
#include "core/value/js_math.h"
#include "core/value/js_number.h"
#include "core/value/json.h"
#include "host/audio_state.h"
#include "host/midi_state.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <numbers>
#include <functional>
#include <cmath>
#include <unordered_map>
#include <utility>

namespace libnoisemaker::backend {

namespace {

bool startsWith(const JsString& text, const char16_t* prefix) { return text.rfind(prefix, 0) == 0; }
bool nullish(const Value& value) { return value.is_undefined() || value.is_null(); }
// a ?? b
Value orElse(const Value& value, const Value& fallback) { return nullish(value) ? fallback : value; }
// typeof value === 'object'
bool isObjectType(const Value& value) {
    return value.is_object() || value.is_array() || value.is_null() || value.is_float32_array();
}
template <typename T>
bool contains(const std::vector<T>& items, const T& item) {
    return std::find(items.begin(), items.end(), item) != items.end();
}
void addUnique(std::vector<JsString>& set, const JsString& item) {
    if (!contains(set, item)) set.push_back(item);
}
const JsString* lookup(const std::vector<std::pair<JsString, JsString>>& map, const JsString& key) {
    for (const auto& [k, v] : map) if (k == key) return &v;
    return nullptr;
}
Value strings(std::initializer_list<const char16_t*> items) {
    Array out;
    for (const char16_t* item : items) out.emplace_back(item);
    return Value(std::move(out));
}
Value textureUsage() { return strings({u"render", u"sample", u"copySrc", u"copyDst", u"storage"}); }

// /^mesh\d+_(positions|normals|uvs)$/
bool isMeshTextureName(const JsString& name) {
    if (!startsWith(name, u"mesh")) return false;
    size_t i = 4;
    while (i < name.size() && name[i] >= u'0' && name[i] <= u'9') ++i;
    if (i == 4 || i >= name.size() || name[i] != u'_') return false;
    const JsString rest = name.substr(i + 1);
    return rest == u"positions" || rest == u"normals" || rest == u"uvs";
}
// /^vol[0-7]$/
bool isVolumeSurface(const JsString& name) {
    return name.size() == 4 && startsWith(name, u"vol") && name[3] >= u'0' && name[3] <= u'7';
}

// preflight.js mrtFormatBytes
double mrtFormatBytes(const Value& format) {
    if (!format.is_string()) return 8;
    const JsString& f = format.as_string();
    if (f == u"rgba32f" || f == u"rgba32float") return 16;
    if (f == u"rgba8" || f == u"rgba8unorm" || f == u"r32f" || f == u"r32float") return 4;
    if (f == u"r16f" || f == u"r16float") return 2;
    if (f == u"r8" || f == u"r8unorm") return 1;
    return 8;
}

// The effects the runtime registry holds, by every name registerEffect gives
// them (func, namespace.func, namespace/effect, namespace.effect, in
// namespace and effect order, a later effect replacing an earlier one), with
// the lifecycle hooks each defines (the catalog's jsHooks).
struct EffectHooks {
    JsString id;  // namespace/effect
    std::vector<JsString> hooks;
    std::vector<JsString> tags;
};
const std::unordered_map<JsString, EffectHooks>& effectHooks() {
    static const std::unordered_map<JsString, EffectHooks> index = [] {
        std::vector<const CatalogFile*> files;
        for (const auto& file : catalog_files()) {
            if (file.path.starts_with("effects/") && file.path.ends_with(".json")) files.push_back(&file);
        }
        std::sort(files.begin(), files.end(), [](const auto* a, const auto* b) { return a->path < b->path; });
        std::unordered_map<JsString, EffectHooks> out;
        for (const CatalogFile* file : files) {
            const std::string_view path = file->path.substr(8, file->path.size() - 8 - 5);
            const size_t slash = path.find('/');
            if (slash == std::string_view::npos) continue;
            const JsString ns = utf8_to_js(path.substr(0, slash));
            const JsString name = utf8_to_js(path.substr(slash + 1));
            const Value definition = json::parse(file->bytes);
            std::vector<JsString> hooks;
            for (const Value& hook : jsv::values(jsv::member(definition, u"jsHooks"))) {
                if (hook.is_string()) hooks.push_back(hook.as_string());
            }
            std::vector<JsString> tags;
            for (const Value& tag : jsv::values(jsv::member(definition, u"tags"))) {
                if (tag.is_string()) tags.push_back(tag.as_string());
            }
            const JsString func = jsv::to_string(jsv::member(definition, u"func"));
            for (const JsString& key : {func, ns + u"." + func, ns + u"/" + name, ns + u"." + name}) {
                out[key] = EffectHooks{ns + u"/" + name, hooks, tags};
            }
        }
        return out;
    }();
    return index;
}
const EffectHooks* getEffect(const Value& key) {
    if (!key.is_string()) return nullptr;
    const auto& index = effectHooks();
    const auto it = index.find(key.as_string());
    return it == index.end() ? nullptr : &it->second;
}
bool hasLifecycleHook(const std::vector<JsString>& hooks, const char16_t* hook) { return contains(hooks, JsString(hook)); }

// The catalog stores hook names, not the provider descriptor. These renderers
// use program-camera@1 only to check the renderer's view globals on update.
bool usesViewProvider(const EffectHooks& effect) {
    return effect.hooks.size() == 1 && effect.hooks.front() == u"onUpdate" &&
           (effect.id == u"render/pointsRender" || effect.id == u"render/pointsBillboardRender" ||
            effect.id == u"render/renderLit3d" || effect.id == u"render/renderLandscape3d" ||
            effect.id == u"render/meshRender");
}

void validateViewGlobals(const Object& globals) {
    const auto finite = [](const Value& value) { return value.is_number() && std::isfinite(value.as_number()); };
    const auto require = [&](const JsString& name, size_t size = 0) {
        const Value* value = globals.find(name);
        if (value && (size == 0 ? finite(*value)
                               : value->is_array() && value->as_array().size() == size &&
                                     std::all_of(value->as_array().begin(), value->as_array().end(), finite))) return;
        throw JsError(u"Error", u"ERR_PORTABLE_EXECUTION_CAPABILITY: noisemaker/program-camera@1 requires renderer global " + name);
    };
    require(u"viewMatrix", 16);
    require(u"projectionMatrix", 16);
    require(u"inverseViewProjection", 16);
    require(u"viewPosition", 3);
    for (const auto* key : {u"viewNear", u"viewFar", u"viewTanHalfFov", u"viewOrthoHeight"}) require(key);
}

}  // namespace

Pipeline::Pipeline(Value graph, WebGPUBackend& backend, Options options)
    : graph_(std::move(graph)), backend_(backend), texturePooling_(options.texturePooling) {
    wallClock_ = [] {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        return static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
    };
    Object proxy;
    proxy.set(u"uniforms", Value(Object{}));
    oscillatorPassProxy_ = Value(std::move(proxy));
}

// this.graph.<key>: only an object graph has members the pipeline reads.
const Value* Pipeline::graphMember(const char16_t* key) const {
    return graph_.is_object() ? graph_.as_object().find(key) : nullptr;
}

const Array* Pipeline::graphPasses(const Value& graph) {
    const Value* passes = graph.is_object() ? graph.as_object().find(u"passes") : nullptr;
    if (!passes || !jsv::truthy(*passes)) return nullptr;
    if (!passes->is_array()) throw JsError(u"Error", u"graph.passes other than an array is outside the port");
    return &passes->as_array();
}

const Array* Pipeline::passes() const { return graphPasses(graph_); }
Array* Pipeline::passes() { return const_cast<Array*>(std::as_const(*this).passes()); }

const Object* Pipeline::textures() const {
    const Value* textures = graphMember(u"textures");
    if (!textures || !jsv::truthy(*textures)) return nullptr;
    if (!textures->is_object()) throw JsError(u"Error", u"graph.textures other than an object is outside the port");
    return &textures->as_object();
}
Object* Pipeline::textures() { return const_cast<Object*>(std::as_const(*this).textures()); }

Surface* Pipeline::surface(const JsString& name) {
    const auto it = surfaceIndex_.find(name);
    return it == surfaceIndex_.end() ? nullptr : &surfaces_[it->second].second;
}

void Pipeline::init(double width, double height) {
    backend_.init();
    compilePrograms();
    resize(width, height);
}

void Pipeline::compilePrograms(const Value* graph) {
    const Value& source = graph ? *graph : graph_;
    const Array* list = graphPasses(source);
    if (!list) return;
    isCompiling_ = true;
    struct Reset {
        bool& flag;
        ~Reset() { flag = false; }
    } reset{isCompiling_};
    // The backend's programs before the call, given back when a program
    // fails, so a rejected candidate never replaces a program the current
    // graph renders with.
    std::unordered_map<JsString, ProgramInfo> accepted = backend_.programsSnapshot();
    try {
        const bool isLegacy1xGraph = !nullish(jsv::get(source, u"shaders"))
            || !nullish(jsv::get(source, u"shadersEdition"));
        std::vector<Value> compiled;
        for (const Value& pass : *list) {
            const Value program = jsv::get(pass, u"program");
            if (std::any_of(compiled.begin(), compiled.end(), [&](const Value& c) { return jsv::same_value_zero(c, program); })) {
                continue;
            }
            const Value spec = resolveProgramSpec(pass, graph);
            if (!jsv::truthy(spec)) {
                Object thrown;
                thrown.set(u"code", Value(u"ERR_PROGRAM_SPEC_MISSING"));
                thrown.set(u"program", jsv::get(pass, u"program"));
                thrown.set(u"pass", jsv::get(pass, u"id"));
                throw ThrownValue(Value(std::move(thrown)));
            }
            if (!program.is_string()) throw JsError(u"Error", u"a program id other than a string is outside the port");
            const Value nsVal = jsv::get(pass, u"effectNamespace");
            const Value keyVal = jsv::get(pass, u"effectKey");
            const bool isUserPass = (nsVal.is_string() && nsVal.as_string() == u"user")
                || (keyVal.is_string() && (startsWith(keyVal.as_string(), u"user.") || startsWith(keyVal.as_string(), u"user/")));
            const bool allowIncludes = !(isLegacy1xGraph && !isUserPass);
            backend_.compileProgram(program.as_string(), spec, allowIncludes);
            compiled.push_back(program);
        }
    } catch (...) {
        restorePrograms(std::move(accepted));
        throw;
    }
}

// The backend gets back the programs it held before the failed compile, and
// releases every entry the restore drops or replaces, the work the
// reference's releaseProgram does on the WebGL2 backend.
void Pipeline::restorePrograms(std::unordered_map<JsString, ProgramInfo> accepted) {
    backend_.restorePrograms(std::move(accepted));
}

// resolveProgramSpec(pass, graph): the graph's spec for the pass's program.
// A graph's programs travel here as an object, whose keys are the pass's
// program ids; the reference's Map branch reads the same member.
Value Pipeline::resolveProgramSpec(const Value& pass, const Value* graph) const {
    const Value& source = graph ? *graph : graph_;
    const Value* programsMember = source.is_object() ? source.as_object().find(u"programs") : nullptr;
    const Value programs = programsMember ? *programsMember : Value();
    return jsv::truthy(programs) && isObjectType(programs)
        ? jsv::member(programs, jsv::to_property_key(jsv::get(pass, u"program"))) : Value();
}

void Pipeline::resize(double width, double height) {
    width_ = width;
    height_ = height;
    const auto before = simulationTextureRecords();
    createSurfaces();
    refreshMipTargets();
    const Value defaultUniforms = collectDefaultUniforms();
    recreateTextures(defaultUniforms);
    initLifecycleEffects();
    initAsyncEffects();
    resetIfRecreated(before);
}

void Pipeline::recompile(Value graph) {
    graph_ = std::move(graph);
    simulation_.reset();
    createSurfaces();
    const Value defaultUniforms = collectDefaultUniforms();
    recreateTextures(defaultUniforms);
    initAsyncEffects();
    initLifecycleEffects();
}

// The base no-op runs for every effect but the three asyncInit overlays,
// which are host inputs (see the header).
void Pipeline::initAsyncEffects() {}

void Pipeline::initLifecycleEffects() {
    const Array* list = passes();
    if (!list) return;
    lifecycleEffects_.clear();
    std::vector<Value> seen;
    for (const Value& pass : *list) {
        const Value effectKey = jsv::get(pass, u"effectKey");
        if (!jsv::truthy(effectKey) ||
            std::any_of(seen.begin(), seen.end(), [&](const Value& s) { return jsv::same_value_zero(s, effectKey); })) {
            continue;
        }
        seen.push_back(effectKey);
        const EffectHooks* effect = getEffect(effectKey);
        if (!effect) continue;
        const std::vector<JsString>* hooks = &effect->hooks;
        if (!hasLifecycleHook(*hooks, u"onInit") && !hasLifecycleHook(*hooks, u"onUpdate") &&
            !hasLifecycleHook(*hooks, u"onDestroy")) {
            continue;
        }
        const JsString& key = effectKey.as_string();
        if (!contains(lifecycleEffects_, key)) lifecycleEffects_.push_back(key);
        if (usesViewProvider(*effect)) continue;
        if (effect->id != u"synth/media") throw JsError(u"Error", u"the lifecycle hooks of " + effect->id + u" are outside the port");
        if (hasLifecycleHook(*hooks, u"onInit") && !initLifecycleDone_.contains(key)) {
            initLifecycleDone_.insert(key);
            mediaImageWidth_ = 1;
            mediaImageHeight_ = 1;
        }
    }
}

Value Pipeline::collectDefaultUniforms() const {
    Object uniforms;
    if (const Array* list = passes()) {
        for (const Value& pass : *list) {
            const Value passUniforms = jsv::get(pass, u"uniforms");
            if (jsv::truthy(passUniforms)) jsv::spread_into(uniforms, passUniforms);
        }
    }
    return Value(std::move(uniforms));
}

// The pipeline's parseGlobalName: the name after "global_", where an empty
// name is no name, as at every caller.
std::optional<JsString> Pipeline::parseGlobalName(const Value& texId) {
    if (!texId.is_string() || !startsWith(texId.as_string(), u"global_") || texId.as_string().size() == 7) {
        return std::nullopt;
    }
    return texId.as_string().substr(7);
}

bool Pipeline::isVolumeSizeUniform(const JsString& name) {
    return name == u"volumeSize" || startsWith(name, u"volumeSize_chain_") || startsWith(name, u"volumeSize_node_") ||
           startsWith(name, u"volumeSize_id_");
}

Value Pipeline::clampVolumeSize(const Value& value) {
    const Value maxTextureSize = jsv::member(backend_.capabilities(), u"maxTextureSize");
    if (!value.is_number() || !jsv::truthy(maxTextureSize)) return value;
    const double v = value.as_number();
    const double max = jsv::to_number(maxTextureSize);
    if (v * v <= max) return value;
    double clamped = 16;
    while ((clamped * 2) * (clamped * 2) <= max && clamped * 2 < v) clamped *= 2;
    return Value(clamped);
}

void Pipeline::resolveGraphTextureSizeFunctions() {
    Array* list = passes();
    if (!list) return;
    std::unordered_map<JsString, double> resolvedByScope;
    for (size_t index = 0; index < list->size(); ++index) {
        Value& pass = (*list)[index];
        const Value uniforms = jsv::member(pass, u"uniforms");
        const Value scoped = jsv::member(pass, u"scopedParams");
        if (!jsv::truthy(uniforms) || !jsv::truthy(scoped)) continue;
        const Value specs = jsv::member(pass, u"uniformSpecs");
        for (const auto& [name, scopedNameValue] : jsv::entries(scoped)) {
            const JsString scopedName = jsv::to_property_key(scopedNameValue);
            if (scopedName.empty()) continue;
            if (name == u"volumeSize" && jsv::truthy(jsv::member(pass, u"inheritsVolumeSize"))) continue;
            if (name == u"stateSize" && jsv::truthy(jsv::member(pass, u"inheritsStateSize"))) continue;
            if (!jsv::in_operator(Value(name), uniforms)) continue;
            const Value value = jsv::get(uniforms, name);
            const Value spec = nullish(specs) ? Value() : jsv::get(specs, name);
            if (!isRuntimeIntegerFunction(value, spec, graph_)) continue;
            const auto found = resolvedByScope.find(scopedName);
            if (found != resolvedByScope.end()) {
                Object& target = pass.as_object()[u"uniforms"].as_object();
                target.set(name, Value(found->second));
                target.set(scopedName, Value(found->second));
                continue;
            }
            const double raw = js::evaluateFrameNumber(jsv::get(value, u"fn").as_string(), globalUniforms_.as_object(),
                                                      jsv::get(value, kIntegerCallSeed).as_number());
            const auto coerced = coerceDiscreteInt(raw, jsv::get(spec, u"min"), jsv::get(spec, u"max"), true);
            if (!coerced.ok)
                throw JsError(u"RangeError", u"Automation value for integer parameter must be finite and within |round(value)| < 2^24 (got " +
                                  jsv::to_string(Value(raw)) + u")");
            Object& target = pass.as_object()[u"uniforms"].as_object();
            target.set(name, Value(coerced.value));
            target.set(scopedName, Value(coerced.value));
            broadcastChainScopedParam(index, name, scopedName);
            resolvedByScope[scopedName] = coerced.value;
        }
    }
}

void Pipeline::clampGraphVolumeSizes() {
    Array* list = passes();
    if (!list) return;
    for (Value& pass : *list) {
        const Value uniforms = jsv::get(pass, u"uniforms");
        if (!jsv::truthy(uniforms)) continue;
        for (const JsString& key : jsv::keys(uniforms)) {
            if (!isVolumeSizeUniform(key)) continue;
            const Value value = jsv::member(uniforms, key);
            if (!value.is_number()) continue;
            const Value clamped = clampVolumeSize(value);
            if (!jsv::strict_equals(clamped, value)) pass.as_object()[u"uniforms"].as_object().set(key, clamped);
        }
    }
}

void Pipeline::applyMrtFormatBudget() {
    const Value budget = jsv::member(backend_.capabilities(), u"maxColorBytesPerSample");
    if (!jsv::truthy(budget) || !passes() || !textures()) return;
    Object& specs = *textures();
    const double limit = jsv::to_number(budget);
    for (const Value& pass : *passes()) {
        const Value outputs = jsv::get(pass, u"outputs");
        if (!jsv::truthy(outputs)) continue;
        const Array texIds = jsv::values(outputs);
        if (texIds.size() <= 1) continue;
        // graph.textures.get(texId): a Map holds only the string ids.
        const auto spec = [&](const Value& texId) -> Value* {
            if (!texId.is_string()) return nullptr;
            return const_cast<Value*>(specs.find(texId.as_string()));
        };
        double total = 0;
        for (const Value& texId : texIds) {
            const Value* found = spec(texId);
            total += mrtFormatBytes(found ? jsv::get(*found, u"format") : Value());
        }
        if (total <= limit) continue;
        for (size_t i = texIds.size(); i-- > 0 && total > limit;) {
            Value* found = spec(texIds[i]);
            if (!found) continue;
            const Value format = jsv::get(*found, u"format");
            if (jsv::strict_equals(format, Value(u"rgba32f")) || jsv::strict_equals(format, Value(u"rgba32float"))) {
                found->as_object().set(u"format", Value(u"rgba16f"));
                total -= 8;
            }
        }
    }
}

void Pipeline::recreateTexturePreserving(const std::optional<JsString>& texId, const Value& spec) {
    if (!texId) throw JsError(u"Error", u"an undefined surface texture id is outside the port");
    const std::shared_ptr<TextureRecord> existing = backend_.textureRecord(*texId);
    struct PreserveGuard {
        WebGPUBackend& backend;
        JsString id;
        bool active = false;
        void arm() noexcept { active = true; }
        void disarm() noexcept { active = false; }
        ~PreserveGuard() {
            if (!active) return;
            try {
                backend.destroyTexture(id);
            } catch (...) {
                // Never terminate if cleanup fails during stack unwinding.
            }
        }
    } preserveGuard{backend_, {}, false};
    if (existing && !existing->is3D && existing->persistent) {
        preserveGuard.id = *texId + u"__preserve_tmp";
        Object temporary;
        temporary.set(u"width", existing->width);
        temporary.set(u"height", existing->height);
        temporary.set(u"format", existing->format);
        temporary.set(u"usage", strings({u"render", u"sample", u"copySrc", u"copyDst"}));
        backend_.createTexture(preserveGuard.id, Value(std::move(temporary)));
        preserveGuard.arm();
        backend_.copyTexture(*texId, preserveGuard.id);
    }
    backend_.destroyTexture(*texId);
    backend_.createTexture(*texId, spec);
    if (preserveGuard.active) {
        backend_.copyTexture(preserveGuard.id, *texId);
        preserveGuard.disarm();
        backend_.destroyTexture(preserveGuard.id);
    }
}

void Pipeline::refreshMipTargets() {
    mipTargets_.clear();
    const Object* specs = textures();
    if (!specs) return;
    for (const JsString& texId : specs->keys()) {
        if (!jsv::truthy(jsv::get(*specs->find(texId), u"mipmaps"))) continue;
        if (startsWith(texId, u"global_")) {
            const std::optional<JsString> name = parseGlobalName(Value(texId));
            if (name) {
                if (const Surface* found = surface(*name)) {
                    mipTargets_.push_back(found->read);
                    mipTargets_.push_back(found->write);
                }
            }
        } else {
            mipTargets_.push_back(texId);
        }
    }
}

void Pipeline::createSurfaces() {
    resolveGraphTextureSizeFunctions();
    clampGraphVolumeSizes();
    applyMrtFormatBudget();

    std::vector<JsString> surfaceNames = {u"o0", u"o1", u"o2", u"o3", u"o4", u"o5", u"o6", u"o7",
                                          u"geo0", u"geo1", u"geo2", u"geo3", u"geo4", u"geo5", u"geo6", u"geo7",
                                          u"vol0", u"vol1", u"vol2", u"vol3", u"vol4", u"vol5", u"vol6", u"vol7"};
    std::vector<JsString> readBeforeWriteSurfaces;
    std::vector<JsString> writtenSurfaces;
    const Value defaultUniforms = collectDefaultUniforms();

    const Array* list = passes();
    if (list) {
        for (const Value& pass : *list) {
            const Value inputs = jsv::get(pass, u"inputs");
            if (jsv::truthy(inputs)) {
                for (const Value& texId : jsv::values(inputs)) {
                    const std::optional<JsString> name = parseGlobalName(texId);
                    if (name && !isMeshTextureName(*name)) {
                        addUnique(surfaceNames, *name);
                        if (!contains(writtenSurfaces, *name)) addUnique(readBeforeWriteSurfaces, *name);
                    }
                }
            }
            const Value outputs = jsv::get(pass, u"outputs");
            const Value written = jsv::truthy(outputs) ? outputs : jsv::get(pass, u"storageTextures");
            if (jsv::truthy(written)) {
                for (const Value& texId : jsv::values(written)) {
                    const std::optional<JsString> name = parseGlobalName(texId);
                    if (name && !isMeshTextureName(*name)) {
                        addUnique(surfaceNames, *name);
                        addUnique(writtenSurfaces, *name);
                    }
                }
            }
        }
    }
    // A surface first written and then read is frame-local scratch, not
    // cross-frame feedback.
    feedbackSurfaces_.emplace();
    for (const JsString& name : readBeforeWriteSurfaces) {
        if (contains(writtenSurfaces, name)) feedbackSurfaces_->push_back(name);
    }

    if (!simulation_) {
        simulation_ = analyzeSimulation(defaultUniforms);
        clock_.reset();
    }

    needsMidiNoteGrid_ = false;
    if (list) {
        for (const Value& pass : *list) {
            const Value inputs = jsv::get(pass, u"inputs");
            if (jsv::truthy(inputs)) {
                for (const Value& texId : jsv::values(inputs)) {
                    if (jsv::strict_equals(texId, Value(u"midiNoteGrid"))) {
                        needsMidiNoteGrid_ = true;
                        break;
                    }
                }
            }
            if (*needsMidiNoteGrid_) break;
        }
    }

    const Object* specs = textures();
    for (const JsString& name : surfaceNames) {
        const bool isVolume = isVolumeSurface(name);
        double surfaceWidth = isVolume ? 64 : width_;
        double surfaceHeight = isVolume ? 4096 : height_;
        Value surfaceFormat(u"rgba16f");

        const Value* texSpec = specs ? specs->find(u"global_" + name) : nullptr;
        if (texSpec && jsv::truthy(*texSpec)) {
            surfaceWidth = resolveDimension(jsv::get(*texSpec, u"width"), width_, defaultUniforms);
            surfaceHeight = resolveDimension(jsv::get(*texSpec, u"height"), height_, defaultUniforms);
            const Value format = jsv::get(*texSpec, u"format");
            if (jsv::truthy(format)) surfaceFormat = format;
        }
        const bool mipmaps = texSpec && jsv::strict_equals(jsv::member(*texSpec, u"mipmaps"), Value(true));
        const bool persistent = texSpec && jsv::strict_equals(jsv::member(*texSpec, u"persistent"), Value(true));
        const auto surfaceSpec = [&] {
            Object spec;
            spec.set(u"width", Value(surfaceWidth));
            spec.set(u"height", Value(surfaceHeight));
            spec.set(u"format", surfaceFormat);
            spec.set(u"usage", textureUsage());
            spec.set(u"mipmaps", Value(mipmaps));
            spec.set(u"persistent", Value(persistent));
            return Value(std::move(spec));
        };

        // Reuse only a complete matching surface (preserves sim state on recompile).
        if (const Surface* old = surface(name)) {
            const TextureRecord* existingRead = old->read ? backend_.texture(*old->read) : nullptr;
            const TextureRecord* existingWrite = old->write ? backend_.texture(*old->write) : nullptr;
            const auto matches = [&](const TextureRecord* tex) {
                return jsv::strict_equals(tex->width, Value(surfaceWidth)) &&
                       jsv::strict_equals(tex->height, Value(surfaceHeight)) &&
                       jsv::strict_equals(tex->format, surfaceFormat);
            };
            if (existingRead && existingWrite && matches(existingRead) && matches(existingWrite)) continue;
            recreateTexturePreserving(u"global_" + name + u"_read", surfaceSpec());
            recreateTexturePreserving(u"global_" + name + u"_write", surfaceSpec());
            continue;
        }

        backend_.createTexture(u"global_" + name + u"_read", surfaceSpec());
        backend_.createTexture(u"global_" + name + u"_write", surfaceSpec());
        Surface created;
        created.read = u"global_" + name + u"_read";
        created.write = u"global_" + name + u"_write";
        surfaceIndex_.emplace(name, surfaces_.size());
        surfaces_.emplace_back(name, std::move(created));
    }

    // Mesh surfaces (mesh0-mesh7): positions, normals and UVs, 256x256 rgba32f.
    for (const JsString name : {u"mesh0", u"mesh1", u"mesh2", u"mesh3", u"mesh4", u"mesh5", u"mesh6", u"mesh7"}) {
        if (surface(name)) continue;
        Surface mesh;
        mesh.mesh = true;
        mesh.positions = u"global_" + name + u"_positions";
        mesh.normals = u"global_" + name + u"_normals";
        mesh.uvs = u"global_" + name + u"_uvs";
        mesh.width = 256;
        mesh.height = 256;
        for (const JsString* id : {&mesh.positions, &mesh.normals, &mesh.uvs}) {
            Object spec;
            spec.set(u"width", Value(256.0));
            spec.set(u"height", Value(256.0));
            spec.set(u"format", Value(u"rgba32f"));
            spec.set(u"usage", textureUsage());
            backend_.createTexture(*id, Value(std::move(spec)));
        }
        surfaceIndex_.emplace(name, surfaces_.size());
        surfaces_.emplace_back(name, std::move(mesh));
    }
}

void Pipeline::recreateTextures(const Value& uniforms) {
    // The reference reads resource dependencies before computing the pool,
    // even for a graph whose outputs are supplied by the host.
    if (const auto* list = passes()) {
        for (const auto& pass : *list) {
            if (nullish(pass)) jsv::get(pass, u"nodeId");
        }
    }
    if (!textures()) return;

    // The pooling plan, after applyMrtFormatBudget() so demoted formats count.
    // A plan that throws leaves the previous one in place.
    std::vector<std::pair<JsString, JsString>> nextAliases =
        texturePooling_ ? buildTexturePoolingPlan() : std::vector<std::pair<JsString, JsString>>{};
    const std::vector<std::pair<JsString, JsString>> previousAliases = std::exchange(textureAliases_, std::move(nextAliases));
    std::vector<Handle> destroyed;
    releaseRegroupedTextures(previousAliases, textureAliases_, destroyed);

    // Each spec is read where the loop reaches it: the specs are the graph's
    // own objects, which nothing in the loop changes.
    for (const JsString& texId : textures()->keys()) {
        const Value spec = *textures()->find(texId);
        const bool isGlobalSurface = startsWith(texId, u"global");
        const Value specWidth = jsv::get(spec, u"width");
        const Value specHeight = jsv::get(spec, u"height");
        // isDynamicDimension: anything but a number.
        if (isGlobalSurface && specWidth.is_number() && specHeight.is_number()) continue;

        const double width = resolveDimension(specWidth, width_, uniforms);
        const double height = resolveDimension(specHeight, height_, uniforms);

        if (isGlobalSurface) {
            // The complete surface name: geo0 contains "o0" but is not o0.
            const std::optional<JsString> name = parseGlobalName(Value(texId));
            const Surface* found = name ? surface(*name) : nullptr;
            if (!found) continue;
            const std::optional<JsString> readTexId = found->read;
            const std::optional<JsString> writeTexId = found->write;

            const Value specFormat = jsv::get(spec, u"format");
            const Value expectedFormat = jsv::truthy(specFormat) ? specFormat : Value(u"rgba16f");
            const TextureRecord* existingRead = readTexId ? backend_.texture(*readTexId) : nullptr;
            const TextureRecord* existingWrite = writeTexId ? backend_.texture(*writeTexId) : nullptr;
            const auto matches = [&](const TextureRecord* tex) {
                return jsv::strict_equals(tex->width, Value(width)) && jsv::strict_equals(tex->height, Value(height)) &&
                       jsv::strict_equals(tex->format, expectedFormat);
            };
            if (existingRead && existingWrite && matches(existingRead) && matches(existingWrite)) continue;

            const auto surfaceSpec = [&] {
                Object out;
                out.set(u"width", Value(width));
                out.set(u"height", Value(height));
                out.set(u"format", expectedFormat);
                out.set(u"usage", textureUsage());
                out.set(u"mipmaps", Value(jsv::strict_equals(jsv::get(spec, u"mipmaps"), Value(true))));
                out.set(u"persistent", Value(jsv::strict_equals(jsv::get(spec, u"persistent"), Value(true))));
                return Value(std::move(out));
            };
            recreateTexturePreserving(readTexId, surfaceSpec());
            recreateTexturePreserving(writeTexId, surfaceSpec());
        } else {
            // A pooled secondary member shares its group's storage texture,
            // created under the primary id and aliased below.
            const JsString* storageId = lookup(textureAliases_, texId);
            if (storageId && *storageId != texId) continue;

            const bool is3D = jsv::truthy(jsv::get(spec, u"is3D"));
            if (const TextureRecord* existing = backend_.texture(texId)) {
                const auto usage = jsv::get(spec, u"usage");
                const auto required = usage.is_array() ? backend_.resolveUsage(usage) : 0u;
                if (jsv::strict_equals(existing->width, Value(width)) && jsv::strict_equals(existing->height, Value(height)) &&
                    jsv::strict_equals(existing->format, jsv::get(spec, u"format")) &&
                    (existing->usage & required) == required) {
                    if (!is3D) continue;
                    // existing.depth is read before the spec's depth resolves.
                    const Value existingDepth = existing->depth;
                    if (jsv::strict_equals(existingDepth, Value(resolveDimension(jsv::get(spec, u"depth"), width, uniforms)))) {
                        continue;
                    }
                }
                destroyed.push_back(existing->handle);
            }

            Object resized;
            jsv::spread_into(resized, spec);
            if (is3D) {
                const double depth = resolveDimension(jsv::get(spec, u"depth"), width, uniforms);
                backend_.destroyTexture(texId);
                resized.set(u"width", Value(width));
                resized.set(u"height", Value(height));
                resized.set(u"depth", Value(depth));
                backend_.createTexture3D(texId, Value(std::move(resized)));
            } else {
                resized.set(u"width", Value(width));
                resized.set(u"height", Value(height));
                recreateTexturePreserving(texId, Value(std::move(resized)));
            }
        }
    }
    applyTextureAliases(destroyed);
    refreshMipTargets();
}

void Pipeline::updateParameterTextures(const Value& uniforms) {
    const auto before = simulationTextureRecords();
    recreateTextures(uniforms);
    refreshMipTargets();
    resetIfRecreated(before);
}

std::vector<std::pair<JsString, JsString>> Pipeline::buildTexturePoolingPlan() const {
    std::vector<std::pair<JsString, JsString>> aliases;
    const Value* allocationsMember = graphMember(u"allocations");
    const Object* specs = textures();
    if (!allocationsMember || !allocationsMember->is_object() || !specs) return aliases;
    const Value& allocations = *allocationsMember;

    // First touch of each texture in pass order. Only string ids can match an
    // allocation key.
    std::vector<std::pair<JsString, bool>> firstTouchIsWrite;
    std::vector<JsString> selfSampled;
    std::vector<JsString> partiallyWritten;
    std::vector<JsString> storageTargets;
    const auto touch = [&](const JsString& texId, bool write) {
        for (const auto& [id, isWrite] : firstTouchIsWrite) if (id == texId) return;
        firstTouchIsWrite.emplace_back(texId, write);
    };
    if (const Array* list = passes()) {
        for (const Value& pass : *list) {
            const Value passInputs = jsv::get(pass, u"inputs");
            const Value passOutputs = jsv::get(pass, u"outputs");
            const Array inputs = jsv::values(jsv::truthy(passInputs) ? passInputs : Value(Object{}));
            Array outputs = jsv::values(jsv::truthy(passOutputs) ? passOutputs : Value(Object{}));
            const Value storage = jsv::get(pass, u"storageTextures");
            if (jsv::truthy(storage)) {
                for (const auto& id : jsv::values(storage)) {
                    if (!id.is_string()) continue;
                    addUnique(storageTargets, id.as_string());
                    outputs.push_back(id);
                }
            }
            // A pass that leaves its target's previous contents observable
            // (scatter draw modes, blending, a viewport that does not clear).
            const bool partial = jsv::truthy(jsv::get(pass, u"drawMode")) || jsv::truthy(jsv::get(pass, u"blend")) ||
                jsv::truthy(jsv::get(pass, u"conditions")) ||
                (jsv::truthy(jsv::get(pass, u"viewport")) && !jsv::truthy(jsv::get(pass, u"clear")));
            if (partial) {
                for (const Value& texId : outputs) if (texId.is_string()) addUnique(partiallyWritten, texId.as_string());
            }
            for (const Value& texId : outputs) {
                if (!texId.is_string()) continue;
                touch(texId.as_string(), true);
                if (std::any_of(inputs.begin(), inputs.end(), [&](const Value& in) { return jsv::same_value_zero(in, texId); })) {
                    addUnique(selfSampled, texId.as_string());
                }
            }
            // The inputs' first touches, each input once, in first-seen order.
            std::vector<Value> unique;
            for (const Value& texId : inputs) {
                if (std::none_of(unique.begin(), unique.end(), [&](const Value& u) { return jsv::same_value_zero(u, texId); })) {
                    unique.push_back(texId);
                }
            }
            for (const Value& texId : unique) if (texId.is_string()) touch(texId.as_string(), false);
        }
    }

    // physicalId -> members, in first-seen order (Map keys compare by SameValueZero).
    std::vector<std::pair<Value, std::vector<JsString>>> groups;
    const Object& allocationMap = allocations.as_object();
    for (const JsString& texId : allocationMap.keys()) {
        const Value physicalId = *allocationMap.find(texId);
        if (!jsv::truthy(physicalId) || !specs->find(texId)) continue;
        // Global surfaces are double-buffered and never pooled.
        if (startsWith(texId, u"global")) continue;
        if (simulation_ && contains(simulation_->clearKeys, texId)) continue;
        const auto first = std::find_if(firstTouchIsWrite.begin(), firstTouchIsWrite.end(),
                                        [&](const auto& entry) { return entry.first == texId; });
        if (first != firstTouchIsWrite.end() && !first->second) continue;
        if (contains(selfSampled, texId) || contains(partiallyWritten, texId)) continue;
        auto group = std::find_if(groups.begin(), groups.end(),
                                  [&](const auto& g) { return jsv::same_value_zero(g.first, physicalId); });
        if (group == groups.end()) {
            groups.emplace_back(physicalId, std::vector<JsString>{});
            group = std::prev(groups.end());
        }
        group->second.push_back(texId);
    }

    for (const auto& [physicalId, members] : groups) {
        (void)physicalId;
        if (members.size() < 2) continue;
        bool poolable = true;
        std::vector<JsString> signatures;
        for (const JsString& id : members) {
            const Value spec = *specs->find(id);
            if (!jsv::truthy(spec) || jsv::strict_equals(jsv::get(spec, u"persistent"), Value(true)) ||
                jsv::strict_equals(jsv::get(spec, u"mipmaps"), Value(true)) ||
                jsv::strict_equals(jsv::get(spec, u"is3D"), Value(true))) {
                poolable = false;
                break;
            }
        }
        if (!poolable) continue;
        for (const JsString& id : members) {
            const Value spec = *specs->find(id);
            const auto usage = jsv::get(spec, u"usage");
            auto flags = usage.is_array() ? usage.as_array() : strings({u"render", u"sample", u"copySrc", u"copyDst"}).as_array();
            if (contains(storageTargets, id) && std::none_of(flags.begin(), flags.end(), [](const Value& flag) {
                    return flag.is_string() && flag.as_string() == u"storage";
                })) {
                poolable = false;
                break;
            }
            std::stable_sort(flags.begin(), flags.end(), [](const Value& a, const Value& b) {
                return jsv::to_string(a) < jsv::to_string(b);
            });
            flags.erase(std::unique(flags.begin(), flags.end(), jsv::same_value_zero), flags.end());
            const Value signature(Array{jsv::get(spec, u"width"), jsv::get(spec, u"height"), jsv::get(spec, u"format"),
                                        Value(std::move(flags))});
            signatures.push_back(utf8_to_js(json::stringify(signature)));
        }
        if (!poolable || std::any_of(signatures.begin(), signatures.end(), [&](const JsString& s) { return s != signatures[0]; })) continue;
        for (const JsString& member : members) {
            bool replaced = false;
            for (auto& [id, storage] : aliases) {
                if (id == member) {
                    storage = members[0];
                    replaced = true;
                }
            }
            if (!replaced) aliases.emplace_back(member, members[0]);
        }
    }
    return aliases;
}

void Pipeline::releaseRegroupedTextures(const std::vector<std::pair<JsString, JsString>>& previousAliases,
                                        const std::vector<std::pair<JsString, JsString>>& nextAliases,
                                        std::vector<Handle>& destroyed) {
    if (previousAliases.empty()) return;
    std::vector<std::pair<JsString, std::vector<JsString>>> groups;
    for (const auto& [member, storage] : previousAliases) {
        auto group = std::find_if(groups.begin(), groups.end(), [&](const auto& g) { return g.first == storage; });
        if (group == groups.end()) {
            groups.emplace_back(storage, std::vector<JsString>{});
            group = std::prev(groups.end());
        }
        group->second.push_back(member);
    }
    for (const auto& [storage, members] : groups) {
        const bool unchanged = std::all_of(members.begin(), members.end(), [&](const JsString& m) {
            const JsString* next = lookup(nextAliases, m);
            return next && *next == storage;
        });
        if (unchanged) continue;
        for (const JsString& member : members) {
            const auto* existing = backend_.texture(member);
            if (!existing) continue;
            if (contains(destroyed, existing->handle)) {
                backend_.removeTextureAlias(member);
            } else {
                destroyed.push_back(existing->handle);
                backend_.destroyTexture(member);
            }
        }
    }
}

void Pipeline::applyTextureAliases(std::vector<Handle>& destroyed) {
    for (const auto& [member, storage] : textureAliases_) {
        if (member == storage) continue;
        const std::shared_ptr<TextureRecord> record = backend_.textureRecord(storage);
        if (!record) continue;
        const std::shared_ptr<TextureRecord> existing = backend_.textureRecord(member);
        if (existing && existing != record) {
            const auto& ids = backend_.textureIds();
            const bool shared = std::any_of(ids.begin(), ids.end(), [&](const auto& id) {
                return id != member && backend_.texture(id) == existing.get();
            });
            if (shared || contains(destroyed, existing->handle)) {
                backend_.removeTextureAlias(member);
            } else {
                destroyed.push_back(existing->handle);
                backend_.destroyTexture(member);
            }
        }
        backend_.setTexture(member, record);
    }
}

Value Pipeline::getResourcePlan() const {
    Object plan;
    plan.set(u"pooling", Value(texturePooling_));
    const Object* specs = textures();
    if (!specs) {
        plan.set(u"allocations", Value(Object{}));
        plan.set(u"sharedTextures", Value(Array{}));
        plan.set(u"textures", Value(Array{}));
        return Value(std::move(plan));
    }
    const Value* allocations = graphMember(u"allocations");
    plan.set(u"allocations", allocations && allocations->is_object() ? *allocations : Value(Object{}));

    // Non-global graph textures grouped by the backend record they resolve to.
    std::vector<std::pair<std::shared_ptr<TextureRecord>, std::vector<JsString>>> records;
    for (const JsString& texId : specs->keys()) {
        if (startsWith(texId, u"global")) continue;
        const std::shared_ptr<TextureRecord> record = backend_.textureRecord(texId);
        if (!record) continue;
        auto group = std::find_if(records.begin(), records.end(), [&](const auto& r) { return r.first == record; });
        if (group == records.end()) {
            records.emplace_back(record, std::vector<JsString>{});
            group = std::prev(records.end());
        }
        group->second.push_back(texId);
    }
    Array textureRecords;
    Array sharedTextures;
    for (const auto& [record, members] : records) {
        // this.backend.textures.get(id), where id is the group's first member.
        const TextureRecord* first = backend_.texture(members[0]);
        Object entry;
        entry.set(u"id", Value(members[0]));
        entry.set(u"width", first ? first->width : Value());
        entry.set(u"height", first ? first->height : Value());
        entry.set(u"format", first ? first->format : Value());
        Array virtualTextures;
        for (const JsString& member : members) virtualTextures.emplace_back(member);
        entry.set(u"virtualTextures", Value(virtualTextures));
        textureRecords.emplace_back(std::move(entry));
        if (members.size() > 1) sharedTextures.emplace_back(std::move(virtualTextures));
    }
    plan.set(u"sharedTextures", Value(std::move(sharedTextures)));
    plan.set(u"textures", Value(std::move(textureRecords)));
    return Value(std::move(plan));
}

double Pipeline::resolveDimension(const Value& spec, double screenSize, const Value& uniforms, double minimum) {
    const double fallback = std::isfinite(screenSize) ? js::max(minimum, std::floor(screenSize)) : minimum;
    const auto dimension = [&](double raw) {
        return std::isfinite(raw) ? js::max(minimum, std::floor(raw)) : fallback;
    };
    if (spec.is_number()) return dimension(spec.as_number());
    if (spec.is_string()) {
        const JsString& text = spec.as_string();
        if (text == u"screen" || text == u"auto" || text == u"input" || text == u"resolution") return fallback;
        if (!text.empty() && text.back() == u'%') return dimension(screenSize * js::parseFloat(text) / 100);
    }

    if (isObjectType(spec) && !spec.is_null()) {
        const auto number = [](const Value& value) -> double {
            try {
                const double n = jsv::to_number(value);
                if (std::isfinite(n)) return n;
            } catch (const std::runtime_error&) {
                // Non-coercible dimensions take the same fallback as nonfinite values.
            }
            return std::numeric_limits<double>::quiet_NaN();
        };
        const auto uniform = [&](const Value& name) {
            if (!name.is_string() || !uniforms.is_object()) return Value();
            const Value* entry = uniforms.as_object().find(name.as_string());
            return entry ? *entry : Value();
        };
        const Value authored = jsv::get(spec, u"default");
        const Value param = jsv::get(spec, u"param");
        if (!param.is_undefined()) {
            const Value multiply = jsv::get(spec, u"multiply");
            const Value power = jsv::get(spec, u"power");
            const Value paramDefault = orElse(jsv::get(spec, u"paramDefault"), Value(64.0));
            const Value value = uniform(param);
            if (value.is_undefined() && (!multiply.is_undefined() || !power.is_undefined()) && !authored.is_undefined())
                return dimension(number(authored));
            const double multiplier = multiply.is_undefined() ? 1 : number(multiply);
            const double exponent = power.is_undefined() ? 1 : number(power);
            const auto transform = [&](const Value& input) {
                const double n = number(input);
                if (!std::isfinite(n) || !std::isfinite(multiplier) || !std::isfinite(exponent))
                    return std::numeric_limits<double>::quiet_NaN();
                return js::pow(n * multiplier, exponent);
            };
            const double computed = transform(orElse(value, paramDefault));
            if (std::isfinite(computed)) return dimension(computed);
            return dimension(authored.is_undefined() ? transform(paramDefault) : number(authored));
        }

        const Value screenDivide = jsv::get(spec, u"screenDivide");
        if (!screenDivide.is_undefined()) {
            const auto divisor = [&](const Value& value) {
                if (nullish(value) || value.is_bool() || (value.is_string() && value.as_string().empty())) return 0.0;
                const double n = number(value);
                return n > 0 ? n : 0.0;
            };
            double d = divisor(uniform(screenDivide));
            if (!d) d = divisor(authored);
            const double resolved = screenSize / (d ? d : 1);
            return std::isfinite(resolved) ? js::max(minimum, js::round(resolved)) : fallback;
        }

        const Value scale = jsv::get(spec, u"scale");
        if (!scale.is_undefined()) {
            const double scaled = screenSize * number(scale);
            double computed = std::isfinite(scaled) ? std::floor(scaled) : fallback;
            const Value clamp = jsv::get(spec, u"clamp");
            if (jsv::truthy(clamp)) {
                const auto low = jsv::get(clamp, u"min");
                const auto high = jsv::get(clamp, u"max");
                if (jsv::is_finite_number(low)) computed = js::max(low.as_number(), computed);
                if (jsv::is_finite_number(high)) computed = js::min(high.as_number(), computed);
            }
            return dimension(computed);
        }
    }

    // An unknown form keeps the screen-size fallback and is reported once as
    // a structured diagnostic; an absent spec is a default.
    if (!nullish(spec)) {
        const JsString key = isObjectType(spec) ? utf8_to_js(json::stringify(spec)) : jsv::to_string(spec);
        if (!warnedDimensionFallbacks_.contains(key)) {
            warnedDimensionFallbacks_.insert(key);
            Object record;
            record.set(u"code", Value(u"ERR_DIMENSION_FALLBACK"));
            record.set(u"backend", Value(WebGPUBackend::getName()));
            record.set(u"stage", Value(u"dimension"));
            record.set(u"spec", Value(key));
            record.set(u"fallback", Value(u"screen"));
            // DiagnosticCollector keeps the last 64.
            diagnostics_.emplace_back(std::move(record));
            if (diagnostics_.size() > 64) diagnostics_.erase(diagnostics_.begin());
        }
    }
    return fallback;
}

// The frame.

namespace {

// g[key][0] = a; g[key][1] = b on an existing array or object.
void setPair(Object& g, const JsString& key, double a, double b) {
    Value& target = g[key];
    if (target.is_array()) {
        Array& array = target.as_array();
        if (array.size() < 2) array.resize(2);
        array[0] = Value(a);
        array[1] = Value(b);
    } else if (target.is_object()) {
        target.as_object().set(u"0", Value(a));
        target.as_object().set(u"1", Value(b));
    } else {
        throw JsError(u"Error", u"a global uniform " + key + u" other than an array or object is outside the port");
    }
}

bool isElementStateKey(const JsString& key) {
    if (!startsWith(key, u"id_") || key.size() <= 4) return false;
    const size_t at = key.find(u'@', 3);
    if (at == JsString::npos || at == 3 || at + 1 >= key.size()) return false;
    return key.find(u'@', at + 1) == JsString::npos;
}

// /^(xyz|vel|rgba|points_trail)_(node_\d+|id_[^@]+@[^@]+)$/
bool isScopedParticleTexture(const JsString& name) {
    for (const JsString prefix : {u"xyz_", u"vel_", u"rgba_", u"points_trail_"}) {
        if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) continue;
        const JsString suffix = name.substr(prefix.size());
        if (startsWith(suffix, u"node_") && suffix.size() > 5) {
            return std::all_of(suffix.begin() + 5, suffix.end(),
                               [](char16_t c) { return c >= u'0' && c <= u'9'; });
        }
        return isElementStateKey(suffix);
    }
    return false;
}
bool endsWith(const JsString& text, const char16_t* suffix) {
    const JsString s(suffix);
    return text.size() >= s.size() && text.compare(text.size() - s.size(), s.size(), s) == 0;
}
// Surfaces that persist their final bindings across frames.
bool isStateSurface(const JsString& name) {
    if (name == u"xyz" || name == u"vel" || name == u"rgba" || name == u"trail") return true;
    if (endsWith(name, u"_xyz") || endsWith(name, u"_vel") || endsWith(name, u"_rgba") || endsWith(name, u"_trail")) return true;
    if (name.find(u"state") != JsString::npos || name.find(u"State") != JsString::npos) return true;
    return isScopedParticleTexture(name);
}

// Structural equality. The reference keys a pass's viewport cache by the
// spec object's identity; a spec changes only when the graph does, which
// brings new passes, so equal values identify the same spec here.
bool sameValue(const Value& a, const Value& b) {
    if (a.kind() != b.kind()) return false;
    switch (a.kind()) {
    case Value::Kind::Undefined:
    case Value::Kind::Null: return true;
    case Value::Kind::Bool: return a.as_bool() == b.as_bool();
    case Value::Kind::Number: return jsv::same_value_zero(a, b);
    case Value::Kind::String:
    case Value::Kind::Function: return a.as_string() == b.as_string();
    case Value::Kind::Float32Array: return a.as_float32_array() == b.as_float32_array();
    case Value::Kind::Array: {
        const Array& x = a.as_array();
        const Array& y = b.as_array();
        if (x.size() != y.size()) return false;
        for (size_t i = 0; i < x.size(); ++i) if (!sameValue(x[i], y[i])) return false;
        return true;
    }
    case Value::Kind::Object: {
        const std::vector<JsString> keys = a.as_object().keys();
        if (keys != b.as_object().keys()) return false;
        for (const JsString& key : keys) if (!sameValue(*a.as_object().find(key), *b.as_object().find(key))) return false;
        return true;
    }
    }
    return false;
}

// Writes { x, y, w, h } into target, in place when it already holds a box.
void setBox(Value& target, double x, double y, double w, double h) {
    if (target.is_object() && target.as_object().keys() == std::vector<JsString>{u"x", u"y", u"w", u"h"}) {
        Object& box = target.as_object();
        box[u"x"] = Value(x);
        box[u"y"] = Value(y);
        box[u"w"] = Value(w);
        box[u"h"] = Value(h);
        return;
    }
    Object box;
    box.set(u"x", Value(x));
    box.set(u"y", Value(y));
    box.set(u"w", Value(w));
    box.set(u"h", Value(h));
    target = Value(std::move(box));
}

}  // namespace

void Pipeline::setTileRegion(std::array<double, 2> offset, std::array<double, 2> fullResolution,
                             std::optional<double> renderScale) {
    tileOffset_ = offset;
    fullResolution_ = fullResolution;
    renderScale_ = renderScale.value_or(1);
}

void Pipeline::clearTileRegion() {
    tileOffset_.reset();
    fullResolution_.reset();
    renderScale_.reset();
}

void Pipeline::updateGlobalUniforms(double time, double deltaTime) {
    ++globalUniformsVersion_;
    Object& g = globalUniforms_.as_object();
    const auto valid = [](double size) { return size > 0 && std::isfinite(size); };
    const double safeWidth = valid(width_) ? width_ : 1;
    const double safeHeight = valid(height_) ? height_ : 1;
    const double w = fullResolution_ && valid((*fullResolution_)[0]) ? (*fullResolution_)[0] : safeWidth;
    const double h = fullResolution_ && valid((*fullResolution_)[1]) ? (*fullResolution_)[1] : safeHeight;
    const double aspect = valid(w / h) ? w / h : 1;
    g.set(u"time", Value(time));
    g.set(u"deltaTime", Value(deltaTime));
    g.set(u"frame", Value(frameIndex_));
    const auto pair = [](double a, double b) { return Value(Array{Value(a), Value(b)}); };
    if (!jsv::truthy(jsv::member(globalUniforms_, u"resolution"))) g.set(u"resolution", pair(width_, height_));
    else setPair(g, u"resolution", width_, height_);
    // Tile uniforms for tiled export; the defaults change nothing.
    if (!jsv::truthy(jsv::member(globalUniforms_, u"tileOffset"))) g.set(u"tileOffset", pair(0, 0));
    if (!jsv::truthy(jsv::member(globalUniforms_, u"fullResolution"))) g.set(u"fullResolution", pair(width_, height_));
    if (tileOffset_) setPair(g, u"tileOffset", (*tileOffset_)[0], (*tileOffset_)[1]);
    else setPair(g, u"tileOffset", 0, 0);
    setPair(g, u"fullResolution", fullResolution_ ? (*fullResolution_)[0] : width_,
            fullResolution_ ? (*fullResolution_)[1] : height_);
    g.set(u"aspect", Value(aspect));
    g.set(u"aspectRatio", Value(aspect));
    g.set(u"aspectInv", Value(std::isfinite(1 / aspect) ? 1 / aspect : 1));
    g.set(u"invFullResolution", pair(std::isfinite(1 / w) ? 1 / w : 0, std::isfinite(1 / h) ? 1 / h : 0));
    // this._renderScale || 1.0
    g.set(u"renderScale", Value(renderScale_ && *renderScale_ != 0 && !std::isnan(*renderScale_) ? *renderScale_ : 1.0));

    // Audio: the 128 waveform and spectrum values.
    if (audioState_) {
        audioAlias_ = audioState_;
        waveformAliased_ = true;
        spectrumAliased_ = true;
    }
    if (audioAlias_ && waveformAliased_) {
        g.set(u"audioWaveform", Value::float32_array(std::vector<float>(audioAlias_->waveform.begin(), audioAlias_->waveform.end())));
    }
    if (audioAlias_ && spectrumAliased_) {
        g.set(u"audioSpectrum", Value::float32_array(std::vector<float>(audioAlias_->spectrum.begin(), audioAlias_->spectrum.end())));
    }
    // MIDI: the note grid (128x16 RGBA float) and the clock; without a state
    // the grid, when a pass reads it, is empty.
    if (external_.midi) {
        backend_.uploadDataTexture(u"midiNoteGrid", external_.midi->noteGrid(), Value(128.0), Value(16.0));
        g.set(u"midiClockCount", Value(external_.midi->clockCount()));
    } else if (needsMidiNoteGrid_.value_or(false)) {
        static const std::vector<float> emptyNoteGrid(128 * 16 * 4, 0.0f);
        backend_.uploadDataTexture(u"midiNoteGrid", emptyNoteGrid, Value(128.0), Value(16.0));
    }
    const Value clockCount = jsv::member(globalUniforms_, u"midiClockCount");
    g.set(u"midiClockCount", jsv::truthy(clockCount) ? clockCount : Value(0.0));

    const auto matrix = [](const DefaultView::Matrix& data) {
        Array values;
        values.reserve(data.size());
        for (float entry : data) values.emplace_back(static_cast<double>(entry));
        return Value(std::move(values));
    };
    try {
        const DefaultView view(width_, height_, tileOffset_, fullResolution_);
        g.set(u"viewMatrix", matrix(view.view));
        g.set(u"projectionMatrix", matrix(view.projection));
        g.set(u"inverseViewProjection", matrix(view.inverseViewProjection));
        g.set(u"viewPosition", Value(Array{Value(0.0), Value(0.0), Value(view.distance)}));
        g.set(u"viewNear", Value(view.nearPlane));
        g.set(u"viewFar", Value(view.farPlane));
        g.set(u"viewTanHalfFov", Value(view.tanHalfFov));
        g.set(u"viewOrthoHeight", Value(2.0));
    } catch (const std::range_error& error) {
        throw JsError(u"RangeError", utf8_to_js(error.what()));
    }
}

// Every managed effect's onUpdate, and the uniforms it returns.
void Pipeline::invokeUpdateHooks() {
    hasRuntimeUniforms_ = false;
    runtimeUniforms_.clear();
    for (const JsString& key : lifecycleEffects_) {
        const EffectHooks* effect = getEffect(Value(key));
        if (!effect || !hasLifecycleHook(effect->hooks, u"onUpdate")) continue;
        if (usesViewProvider(*effect)) {
            validateViewGlobals(globalUniforms_.as_object());
            continue;
        }
        // synth/media's onUpdate: its media dimensions as imageSize.
        const auto orOne = [](double v) { return v == 0 || std::isnan(v) ? 1.0 : v; };
        Object uniforms;
        uniforms.set(u"imageSize", Value(Array{Value(orOne(mediaImageWidth_)), Value(orOne(mediaImageHeight_))}));
        runtimeUniforms_.emplace_back(key, Value(std::move(uniforms)));
        hasRuntimeUniforms_ = true;
    }
}

namespace {
bool legacyGraph(const Value& graph) {
    const Value version = jsv::get_opt(graph, u"shaders");
    return version.is_string() && isLegacy1xShadersVersion(version.as_string());
}

bool boundVector(const Value& value) {
    return value.is_array() && std::any_of(value.as_array().begin(), value.as_array().end(), isAutomationValue);
}

bool boundValue(const Value& value) {
    return isAutomationValue(value) || boundVector(value);
}

Value componentRange(const Value& spec, size_t index) {
    Object bounds;
    for (const auto key : {u"min", u"max"}) {
        const Value bound = jsv::get_opt(spec, key);
        if (bound.is_array() && index >= bound.as_array().size()) return {};
        const Value& number = bound.is_array() ? bound.as_array()[index] : bound;
        if (!jsv::is_finite_number(number)) return {};
        bounds.set(key, number);
    }
    return Value(std::move(bounds));
}
}

// The pass, or the proxy carrying its uniforms with automation values
// evaluated for the frame (resolvePassUniforms with resolveUniformValue).
Value* Pipeline::resolvePassUniforms(Value& pass, double time) {
    const Value uniforms = jsv::get(pass, u"uniforms");
    if (!jsv::truthy(uniforms)) return &pass;

    // Drop the keys the pass does not carry: a stale key left behind would
    // suppress the global uniform of the same name when the buffer merges.
    Object& resolved = resolvedUniforms_.as_object();
    const bool passIsObject = uniforms.is_object();
    for (const JsString& key : resolved.keys()) {
        if (!passIsObject || !uniforms.as_object().has(key)) resolved.erase(key);
        else resolved.set(key, Value());
    }

    bool hasOscillators = false;
    const Value uniformSpecs = jsv::get(pass, u"uniformSpecs");
    for (const auto& [name, value] : jsv::entries(uniforms)) {
        const Value spec = nullish(uniformSpecs) ? Value() : jsv::get(uniformSpecs, name);
        const bool frameFunction = isRuntimeIntegerFunction(value, spec, graph_) && [&] {
            const auto scoped = jsv::get_opt(pass, u"scopedParams");
            // A size allocated from a scoped default stays fixed for its consumers too.
            return !(scoped.is_object() && scoped.as_object().has(name)) &&
                   !(name == u"stateSize" && jsv::truthy(jsv::get(pass, u"inheritsStateSize"))) &&
                   !(name == u"volumeSize" && jsv::truthy(jsv::get(pass, u"inheritsVolumeSize")));
        }();
        if (boundVector(value)) {
            Array components = value.as_array();
            for (size_t i = 0; i < components.size(); ++i) {
                if (!isAutomationValue(components[i])) continue;
                components[i] = Value(evaluateAutomation(components[i], time, componentRange(spec, i), external_, wallClock_()));
            }
            jsv::set_plain(resolved, name, Value(std::move(components)));
            hasOscillators = true;
        } else if (frameFunction || isAutomationValue(value)) {
            double result = frameFunction
                ? js::evaluateFrameNumber(jsv::get(value, u"fn").as_string(), globalUniforms_.as_object(),
                                          jsv::get(value, kIntegerCallSeed).as_number())
                : evaluateAutomation(value, time, spec, external_, wallClock_());
            if (jsv::strict_equals(jsv::get_opt(spec, u"type"), Value(u"int"))) {
                if (legacyGraph(graph_)) {
                    if (jsv::truthy(jsv::get(spec, u"legacyRound"))) result = js::round(result);
                } else {
                    const auto integer = coerceDiscreteInt(result, jsv::get(spec, u"min"), jsv::get(spec, u"max"), frameFunction);
                    if (!integer.ok)
                        throw JsError(u"RangeError", u"Automation value for integer parameter must be finite and within |round(value)| < 2^24 (got " +
                                      jsv::to_string(Value(result)) + u")");
                    result = integer.value;
                }
            }
            jsv::set_plain(resolved, name, Value(result));
            hasOscillators = true;
        } else {
            jsv::set_plain(resolved, name, value);
            // resolved !== value holds only for NaN.
            if (value.is_number() && std::isnan(value.as_number())) hasOscillators = true;
        }
    }
    if (!hasOscillators) return &pass;

    Object& proxy = oscillatorPassProxy_.as_object();
    for (const char16_t* key : {u"id", u"program", u"effectKey", u"inputs", u"outputs", u"clear", u"blend",
                                u"drawMode", u"count", u"repeat", u"conditions", u"viewport", u"viewportResolved",
                                u"drawBuffers", u"storageTextures", u"samplerTypes", u"entryPoint", u"uniformSpecs"}) {
        proxy.set(key, jsv::get(pass, key));
    }
    // The proxy takes the resolved object; the next resolution fills the other.
    std::swap(proxy[u"uniforms"], resolvedUniforms_);
    return &oscillatorPassProxy_;
}

bool Pipeline::shouldSkipPass(const Value& pass) const {
    const Value conditions = jsv::get(pass, u"conditions");
    if (!jsv::truthy(conditions)) return false;
    const Value skipIf = jsv::get(conditions, u"skipIf");
    const Value runIf = jsv::get(conditions, u"runIf");
    const auto matches = [&](const Value& condition) {
        const auto name = jsv::to_property_key(jsv::get(condition, u"uniform"));
        const auto own = [&](const Value& obj) {
            return obj.is_object() && obj.as_object().has(name) ? jsv::get(obj, name) : Value();
        };
        const auto local = own(jsv::get(pass, u"uniforms"));
        return jsv::strict_equals(nullish(local) ? own(globalUniforms_) : local, jsv::get(condition, u"equals"));
    };
    if (skipIf.is_array()) {
        for (const auto& condition : skipIf.as_array()) {
            if (!condition.is_null() && isObjectType(condition) && matches(condition)) return true;
        }
    }
    if (runIf.is_array()) {
        for (const auto& condition : runIf.as_array()) {
            if (!condition.is_null() && isObjectType(condition) && !matches(condition)) return true;
        }
    }
    return false;
}

double Pipeline::resolveRepeatCount(const Value& pass) const {
    const Value repeat = jsv::get(pass, u"repeat");
    if (!jsv::truthy(repeat)) return 1;
    if (repeat.is_number()) return js::max(1, std::floor(repeat.as_number()));
    // A uniform name: the global value, else the pass's.
    if (repeat.is_string()) {
        Value value = jsv::member(globalUniforms_, repeat.as_string());
        if (nullish(value)) {
            const Value uniforms = jsv::get(pass, u"uniforms");
            value = nullish(uniforms) ? Value() : jsv::get(uniforms, repeat.as_string());
        }
        if (value.is_number()) return js::max(1, std::floor(value.as_number()));
    }
    return 1;
}

// The authored viewport resolved to { x, y, w, h } on viewportResolved. The
// cache lives on the compiled pass (cacheHolder) as hidden members: the spec
// it was made for, and the box, or null for a numeric spec, which passes
// through unchanged.
void Pipeline::resolvePassViewport(Value& pass, Value& cacheHolder) {
    const Value spec = jsv::get(cacheHolder, u"viewport");
    if (!jsv::truthy(spec) || !isObjectType(spec)) return;
    Object& holder = cacheHolder.as_object();
    const auto setResolved = [&](const Value& resolved) {
        holder.set(u"viewportResolved", resolved);
        if (&pass != &cacheHolder) pass.as_object().set(u"viewportResolved", resolved);
    };

    const Value* source = holder.find(u"_viewportSpecSource");
    if (!source || !sameValue(*source, spec)) {
        holder.define_hidden(u"_viewportSpecSource", spec);
        const bool numericBox = jsv::get(spec, u"x").is_number() && jsv::get(spec, u"y").is_number() &&
                                jsv::get(spec, u"w").is_number() && jsv::get(spec, u"h").is_number();
        if (numericBox) {
            holder.define_hidden(u"_viewportBox", Value::null());
            setResolved(spec);
            return;
        }
        Object box;
        for (const char16_t* key : {u"x", u"y", u"w", u"h"}) box.set(key, Value(0.0));
        holder.define_hidden(u"_viewportBox", Value(std::move(box)));
    }
    if (holder.find(u"_viewportBox")->is_null()) {
        if (&pass != &cacheHolder) pass.as_object().set(u"viewportResolved", spec);
        return;
    }

    // The reference writes each member into its one box as it resolves it.
    const Value passUniforms = jsv::get(pass, u"uniforms");
    const Value uniforms = jsv::truthy(passUniforms) ? passUniforms : Value(Object{});
    const double x = resolveDimension(orElse(jsv::get(spec, u"x"), Value(0.0)), width_, uniforms, 0);
    const double y = resolveDimension(orElse(jsv::get(spec, u"y"), Value(0.0)), height_, uniforms, 0);
    const Value widthSpec = orElse(jsv::get(spec, u"w"), jsv::get(spec, u"width"));
    const Value heightSpec = orElse(jsv::get(spec, u"h"), jsv::get(spec, u"height"));
    const double w = widthSpec.is_undefined() ? width_ : resolveDimension(widthSpec, width_, uniforms);
    const double h = heightSpec.is_undefined() ? height_ : resolveDimension(heightSpec, height_, uniforms);
    setBox(holder[u"_viewportBox"], x, y, w, h);
    setBox(holder[u"viewportResolved"], x, y, w, h);
    if (&pass != &cacheHolder) setBox(pass.as_object()[u"viewportResolved"], x, y, w, h);
}

// A repeated pass's frame-local ping-pong bindings, mirrored into the
// cross-frame surface record after each iteration.
void Pipeline::adoptIterationBindings(const Value& pass) {
    const Value outputs = jsv::get(pass, u"outputs");
    const Value written = jsv::truthy(outputs) ? outputs : jsv::get(pass, u"storageTextures");
    if (!jsv::truthy(written)) return;
    for (const Value& outputName : jsv::values(written)) {
        if (!outputName.is_string()) continue;
        const std::optional<JsString> name = parseGlobalName(outputName);
        if (!name) continue;
        Surface* target = surface(*name);
        if (!target) continue;
        if (const auto* read = frameReadTextures_.get(*name); read && *read) target->read = *read;
        if (const auto* write = frameWriteTextures_.get(*name); write && *write) target->write = *write;
    }
}

// Within-frame ping-pong: after a pass writes a surface, later passes read
// what it wrote and write the buffer it read.
void Pipeline::updateFrameSurfaceBindings(const Value& pass, const FrameState& state) {
    const Value outputs = jsv::get(pass, u"outputs");
    const Value written = jsv::truthy(outputs) ? outputs : jsv::get(pass, u"storageTextures");
    if (!jsv::truthy(written)) return;
    for (const Value& outputName : jsv::values(written)) {
        if (!outputName.is_string()) continue;
        const std::optional<JsString> name = parseGlobalName(outputName);
        if (!name) continue;
        Value writeId;
        for (const auto& [key, id] : state.writeSurfaces) if (key == *name) writeId = id;
        if (!jsv::truthy(writeId)) continue;
        const auto* current = frameReadTextures_.get(*name);
        const std::optional<JsString> currentReadId = current ? *current : std::nullopt;
        frameReadTextures_.set(*name, writeId.as_string());
        if (currentReadId && !currentReadId->empty()) frameWriteTextures_.set(*name, currentReadId);
    }
}

namespace {
Array passTargets(const Value& pass) {
    const Value outputs = jsv::get(pass, u"outputs");
    const Value written = jsv::truthy(outputs) ? outputs : jsv::get(pass, u"storageTextures");
    return jsv::truthy(written) ? jsv::values(written) : Array{};
}
}

bool Pipeline::viewportCoversOutputs(const Value& pass, const Value& defaults) {
    const Value viewport = jsv::get(pass, u"viewport");
    if (!viewport.is_object()) return false;
    for (const auto key : {u"x", u"y"}) {
        if (!jsv::strict_equals(orElse(jsv::get(viewport, key), Value(0.0)), Value(0.0))) return false;
    }
    const Value w = orElse(jsv::get(viewport, u"width"), jsv::get(viewport, u"w"));
    const Value h = orElse(jsv::get(viewport, u"height"), jsv::get(viewport, u"h"));
    if (w.is_undefined() || h.is_undefined()) return false;
    Value scoped = defaults;
    const Value uniforms = jsv::get(pass, u"uniforms");
    if (jsv::truthy(uniforms)) jsv::spread_into(scoped.as_object(), uniforms);
    const double width = resolveDimension(w, width_, scoped);
    const double height = resolveDimension(h, height_, scoped);
    const Object* specs = textures();
    const Array targets = passTargets(pass);
    if (!specs || targets.empty()) return false;
    for (const auto& id : targets) {
        if (!id.is_string()) return false;
        const Value* spec = specs->find(id.as_string());
        if (!spec || !jsv::truthy(*spec) ||
            resolveDimension(jsv::get(*spec, u"width"), width_, defaults) != width ||
            resolveDimension(jsv::get(*spec, u"height"), height_, defaults) != height) return false;
    }
    return true;
}

// A texture read before a definite write carries state across renders.
// Step its readers, writers and their dependencies in graph order.
Pipeline::Simulation Pipeline::analyzeSimulation(const Value& defaults) {
    Simulation sim;
    const Array* list = passes();
    if (!list) return sim;
    const size_t count = list->size();
    sim.stepPasses.resize(count);
    using Keys = std::vector<JsString>;
    std::vector<Keys> reads(count), writes(count);
    const auto keys = [](const Array& ids) {
        Keys result;
        for (const auto& id : ids) {
            if (!id.is_string() || id.as_string().empty()) continue;
            if (const auto name = parseGlobalName(id)) {
                if (!isMeshTextureName(*name)) addUnique(result, u"global:" + *name);
            } else addUnique(result, id.as_string());
        }
        return result;
    };
    const auto inputs = [](const Value& pass) {
        const Value values = jsv::get(pass, u"inputs");
        return jsv::truthy(values) ? jsv::values(values) : Array{};
    };
    std::unordered_set<JsString> written, definite;
    Keys readBeforeWrite;
    std::unordered_map<JsString, std::vector<size_t>> readers;
    for (size_t i = 0; i < count; ++i) {
        const Value& pass = (*list)[i];
        reads[i] = keys(inputs(pass));
        writes[i] = keys(passTargets(pass));
        const bool partialViewport = jsv::truthy(jsv::get(pass, u"viewport")) &&
            !jsv::truthy(jsv::get(pass, u"clear")) && !viewportCoversOutputs(pass, defaults);
        const bool partial = partialViewport || jsv::truthy(jsv::get(pass, u"drawMode")) || jsv::truthy(jsv::get(pass, u"blend"));
        if (partial) for (const auto& key : writes[i]) addUnique(reads[i], key);
        for (const auto& key : reads[i]) {
            if (definite.contains(key)) continue;
            addUnique(readBeforeWrite, key);
            readers[key].push_back(i);
        }
        for (const auto& key : writes[i]) {
            written.insert(key);
            if (!partial && !jsv::truthy(jsv::get(pass, u"conditions"))) definite.insert(key);
        }
    }
    Keys state;
    for (const auto& key : readBeforeWrite) if (written.contains(key)) state.push_back(key);
    if (state.empty()) return sim;

    std::vector<size_t> steps;
    const auto addStep = [&](size_t i) {
        if (sim.stepPasses[i]) return;
        sim.stepPasses[i] = true;
        steps.push_back(i);
    };
    const auto intersects = [](const Keys& a, const Keys& b) {
        return std::any_of(a.begin(), a.end(), [&](const auto& key) { return contains(b, key); });
    };
    for (size_t i = 0; i < count; ++i) if (intersects(writes[i], state)) addStep(i);
    for (const auto& key : state) for (const auto reader : readers[key]) addStep(reader);

    // Retain earlier producers, earlier writes and reads before a later
    // overwrite. Moving any of these to draw time would change what is read.
    for (size_t n = 0; n < steps.size(); ++n) {
        const auto i = steps[n];
        for (size_t j = 0; j < i; ++j) {
            if (sim.stepPasses[j]) continue;
            if (intersects(writes[j], reads[i]) || intersects(writes[j], writes[i]) ||
                intersects(reads[j], writes[i])) addStep(j);
        }
    }
    sim.clearKeys = state;
    const Object* specs = textures();
    for (const auto i : steps) {
        const Value& pass = (*list)[i];
        for (const auto& id : inputs(pass)) {
            const Value* spec = specs && id.is_string() ? specs->find(id.as_string()) : nullptr;
            if (spec && jsv::strict_equals(jsv::get_opt(*spec, u"mipmaps"), Value(true))) {
                throw JsError(u"Error", u"Pass " + jsv::to_string(jsv::get(pass, u"id")) +
                    u" is a simulation step that samples the mipmapped texture " + id.as_string() +
                    u"; its mips regenerate once a render, not once a step");
            }
        }
        for (const auto& key : writes[i]) addUnique(sim.clearKeys, key);
    }
    for (size_t i = 0; i < count; ++i) {
        for (const auto& key : writes[i]) {
            if (startsWith(key, u"global:") && !contains(state, key))
                addUnique(sim.stepPasses[i] ? sim.stepSurfaces : sim.drawSurfaces, key.substr(7));
        }
    }
    std::erase_if(sim.drawSurfaces, [&](const JsString& name) { return contains(sim.stepSurfaces, name); });
    return sim;
}

Pipeline::TextureHandles Pipeline::simulationTextureRecords() const {
    TextureHandles records;
    if (!simulation_) return records;
    const auto remember = [&](const JsString& id) {
        if (const auto* record = backend_.texture(id)) records.emplace_back(id, record->handle);
    };
    for (const auto& key : simulation_->clearKeys) {
        if (startsWith(key, u"global:")) {
            const JsString id = u"global_" + key.substr(7);
            remember(id + u"_read");
            remember(id + u"_write");
        } else remember(key);
    }
    return records;
}

void Pipeline::resetIfRecreated(const TextureHandles& before) {
    const Object* specs = textures();
    for (const auto& [id, handle] : before) {
        if (const auto* current = backend_.texture(id); current && current->handle == handle) continue;
        JsString base = id;
        if (base.ends_with(u"_read")) base.resize(base.size() - 5);
        else if (base.ends_with(u"_write")) base.resize(base.size() - 6);
        const Value* spec = specs ? specs->find(parseGlobalName(Value(base)) ? base : id) : nullptr;
        if (spec && jsv::strict_equals(jsv::get_opt(*spec, u"persistent"), Value(true))) continue;
        clock_.reset();
        return;
    }
}

void Pipeline::resetSimulation(std::optional<double> time) {
    if (simulation_) {
        for (const auto& key : simulation_->clearKeys) {
            if (startsWith(key, u"global:")) clearSurface(key.substr(7));
            else if (backend_.texture(key)) backend_.clearTexture(key);
        }
    }
    clock_.reset();
    if (time) syncTime(*time);
}

void Pipeline::syncTime(double time) {
    lastTime_ = time;
    hasTimeReference_ = true;
    clock_.seek(time);
}

bool Pipeline::keepsFinalBindings(const JsString& name) const {
    if (isStateSurface(name) || (feedbackSurfaces_ && contains(*feedbackSurfaces_, name))) return true;
    const Object* specs = textures();
    const Value* spec = specs ? specs->find(u"global_" + name) : nullptr;
    return spec && jsv::strict_equals(jsv::get_opt(*spec, u"persistent"), Value(true));
}

void Pipeline::swapPhaseSurfaces(const std::vector<JsString>& names, PhaseStart& previous) {
    PhaseStart next;
    for (const auto& name : names) {
        if (keepsFinalBindings(name)) continue;
        const auto* read = frameReadTextures_.get(name);
        const auto* write = frameWriteTextures_.get(name);
        if (!read || !write || !*read || !*write) continue;
        if (const auto prior = previous.find(name); prior != previous.end()) {
            const auto& [r, w] = prior->second;
            if ((**read == r && **write == w) || (**read == w && **write == r)) {
                frameReadTextures_.set(name, w);
                frameWriteTextures_.set(name, r);
            }
        }
        next.emplace(name, std::make_pair(**read, **write));
    }
    previous = std::move(next);
}

// State, feedback and persistent surfaces keep the frame's final bindings;
// display surfaces swap.
void Pipeline::swapBuffers() {
    for (auto& [name, target] : surfaces_) {
        target.currentFrame = frameIndex_;
        if (target.mesh) target.meshCurrentFrame = true;
        if (keepsFinalBindings(name)) {
            const auto* finalRead = frameReadTextures_.get(name);
            const auto* finalWrite = frameWriteTextures_.get(name);
            if (finalRead && *finalRead && !(*finalRead)->empty() && finalWrite && *finalWrite && !(*finalWrite)->empty()) {
                target.read = *finalRead;
                target.write = *finalWrite;
            }
        } else {
            std::swap(target.read, target.write);
        }
    }
}

const std::optional<JsString>* Pipeline::FrameBindings::get(const JsString& name) const {
    const auto it = index_.find(name);
    return it == index_.end() ? nullptr : &entries_[it->second].second;
}

void Pipeline::FrameBindings::set(const JsString& name, std::optional<JsString> id) {
    const auto [it, inserted] = index_.emplace(name, entries_.size());
    if (inserted) entries_.emplace_back(name, std::move(id));
    else entries_[it->second].second = std::move(id);
}

void Pipeline::FrameBindings::clear() {
    entries_.clear();
    index_.clear();
}

void Pipeline::setSurfaceTextures(const JsString& name, JsString read, JsString write) {
    if (Surface* target = surface(name)) {
        target->read = std::move(read);
        target->write = std::move(write);
    }
}

void Pipeline::resetFrameState() {
    // A new object: no global aliases an audio state's arrays any more.
    globalUniforms_ = Value(Object{});
    ++globalUniformsVersion_;
    audioAlias_.reset();
    waveformAliased_ = false;
    spectrumAliased_ = false;
    frameIndex_ = 0;
    lastTime_ = 0;
    hasTimeReference_ = false;
    // The page clears presentation state without rewinding the simulation.
}

bool Pipeline::hasSimulation() const {
    return simulation_ && !simulation_->clearKeys.empty() && !legacyGraph(graph_);
}

// The global uniforms are copied when they have changed since the last call
// (they change once per frame, before the passes).
const FrameState& Pipeline::getFrameState() {
    FrameState& state = frameState_;
    if (frameStateVersion_ != globalUniformsVersion_) {
        state.globalUniforms = globalUniforms_;
        frameStateVersion_ = globalUniformsVersion_;
    }
    state.surfaces.clear();
    state.writeSurfaces.clear();
    for (const auto& [name, target] : surfaces_) {
        const auto* read = frameReadTextures_.get(name);
        const std::optional<JsString> readId = read && *read ? *read : target.read;
        if (readId && backend_.texture(*readId)) state.surfaces.emplace_back(name, *readId);
        const auto* write = frameWriteTextures_.get(name);
        const std::optional<JsString> writeId = write && *write ? *write : target.write;
        state.writeSurfaces.emplace_back(name, writeId ? Value(*writeId) : Value());
    }
    state.frameIndex = frameIndex_;
    state.time = lastTime_;
    const Value* renderSurface = graphMember(u"renderSurface");
    state.renderSurface = renderSurface ? *renderSurface : Value();
    state.screenWidth = Value(width_);
    state.screenHeight = Value(height_);
    return state;
}

void Pipeline::clearSurface(const JsString& name) {
    const Surface* target = surface(name);
    if (!target) return;
    if (target->read) backend_.clearTexture(*target->read);
    if (target->write) backend_.clearTexture(*target->write);
}

double Pipeline::executeGraphPass(Value& originalPass, double time, std::unordered_set<JsString>* written) {
    double passCount = 0;
    // The authored viewport resolves before and after the uniforms do.
    const bool hasViewport = !jsv::get(originalPass, u"viewport").is_undefined();
    if (hasViewport) resolvePassViewport(originalPass, originalPass);
    Value* pass = resolvePassUniforms(originalPass, time);
    if (hasViewport) resolvePassViewport(*pass, originalPass);
    // onUpdate uniforms bind only where the pass resolves no value.
    Value withRuntime;
    if (hasRuntimeUniforms_) {
        const Value effectKey = jsv::get(*pass, u"effectKey");
        const Value* runtime = nullptr;
        if (effectKey.is_string()) {
            for (const auto& [key, uniforms] : runtimeUniforms_) if (key == effectKey.as_string()) runtime = &uniforms;
        }
        if (runtime) {
            const Value passUniforms = jsv::get(*pass, u"uniforms");
            Object merged;
            if (!nullish(passUniforms)) jsv::spread_into(merged, passUniforms);
            for (const auto& [key, value] : jsv::entries(*runtime)) {
                if (jsv::member(Value(merged), key).is_undefined()) merged.set(key, value);
            }
            Object copy;
            jsv::spread_into(copy, *pass);
            copy.set(u"uniforms", Value(std::move(merged)));
            withRuntime = Value(std::move(copy));
            pass = &withRuntime;
        }
    }
    const Value func = jsv::get(originalPass, u"effectFunc");
    Value rotated;
    if (jsv::strict_equals(jsv::get(originalPass, u"effectNamespace"), Value(u"render")) && func.is_string() &&
        (func.as_string() == u"renderLandscape3d" || func.as_string() == u"pointsRender" ||
         func.as_string() == u"pointsBillboardRender") && !legacyGraph(graph_)) {
        const Value degrees = jsv::get_opt(jsv::get(*pass, u"uniforms"), u"rotation");
        if (degrees.is_number() || degrees.is_array() || degrees.is_float32_array()) {
            const auto radians = [](const Value& v) { return Value(jsv::to_number(v) * std::numbers::pi / 180); };
            Value rotation;
            if (degrees.is_number()) rotation = radians(degrees);
            else {
                Array angles = jsv::values(degrees);
                for (auto& value : angles) value = radians(value);
                rotation = Value(std::move(angles));
            }
            rotated = *pass;
            rotated.as_object()[u"uniforms"].as_object().set(u"rotation", std::move(rotation));
            pass = &rotated;
        }
    }
    if (shouldSkipPass(*pass)) return 0;

    const double repeatCount = resolveRepeatCount(*pass);
    for (double iteration = 0; iteration < repeatCount; ++iteration) {
        const FrameState& state = getFrameState();
        backend_.executePass(*pass, state);
        ++passCount;
        updateFrameSurfaceBindings(*pass, state);
        if (repeatCount > 1) adoptIterationBindings(*pass);
    }
    if (written && passCount > 0) {
        for (const auto& output : passTargets(*pass))
            if (const auto name = parseGlobalName(output)) written->insert(*name);
    }
    return passCount;
}

void Pipeline::render(double time) {
    if (isCompiling_) return;

    const bool simulate = hasSimulation();
    SimulationClock::Result tick;
    double delta = hasTimeReference_ ? time - lastTime_ : 0;
    if (delta < 0) delta += 1;
    if (simulate) {
        tick = clock_.advance(time, !loopRunning_);
        delta = tick.deltaTime;
    }
    hasTimeReference_ = true;
    lastTime_ = time;
    updateGlobalUniforms(time, delta);
    invokeUpdateHooks();

    frameReadTextures_.clear();
    frameWriteTextures_.clear();
    for (const auto& [name, target] : surfaces_) {
        frameReadTextures_.set(name, target.read);
        frameWriteTextures_.set(name, target.write);
    }
    if (simulate) {
        if (tick.start) {
            stepStart_.clear();
            drawStart_.clear();
        }
        swapPhaseSurfaces(simulation_->drawSurfaces, drawStart_);
    }

    double passCount = 0;
    std::unordered_set<JsString> written;
    Array* list = passes();
    backend_.beginFrame();
    try {
        if (simulate) {
            const auto setTime = [&](double t, double dt, double frame) {
                ++globalUniformsVersion_;
                Object& g = globalUniforms_.as_object();
                g.set(u"time", Value(t));
                g.set(u"deltaTime", Value(dt));
                g.set(u"frame", Value(frame));
            };
            int64_t frame = clock_.stepsSinceStart() - static_cast<int64_t>(tick.steps.size());
            for (const auto step : tick.steps) {
                swapPhaseSurfaces(simulation_->stepSurfaces, stepStart_);
                const double stepTime = clock_.stepTime(step);
                setTime(stepTime, clock_.stepSize(), static_cast<double>(frame++));
                for (size_t i = 0; i < list->size(); ++i) {
                    if (simulation_->stepPasses[i]) passCount += executeGraphPass((*list)[i], stepTime, &written);
                }
            }
            setTime(time, delta, frameIndex_);
        }
        if (list) {
            for (size_t i = 0; i < list->size(); ++i) {
                if (simulate && simulation_->stepPasses[i]) continue;
                passCount += executeGraphPass((*list)[i], time, simulate ? &written : nullptr);
            }
        }
    } catch (...) {
        if (simulate) backend_.endFrame();
        else backend_.abortFrame();
        throw;
    }

    try {
        if (!mipTargets_.empty()) {
            std::vector<JsString> ids;
            for (const auto& id : mipTargets_) if (id) ids.push_back(*id);
            backend_.generateMipmaps(ids);
        }
        backend_.endFrame();
    } catch (...) {
        backend_.abortFrame();
        throw;
    }
    if (simulate) {
        for (auto& [name, target] : surfaces_) {
            target.currentFrame = frameIndex_;
            if (target.mesh) target.meshCurrentFrame = true;
            if (!written.contains(name)) continue;
            const auto* read = frameReadTextures_.get(name);
            const auto* write = frameWriteTextures_.get(name);
            if (read && *read && write && *write) {
                target.read = *read;
                target.write = *write;
            }
        }
    } else swapBuffers();
    lastPassCount_ = passCount;
    ++frameIndex_;
}

// Parameters.

namespace {
// /_node_\d+$/, /_chain_\d+$/, or /_id_[^@]+@[^@]+$/
bool isScopedName(const JsString& name) {
    const size_t idPos = name.find(u"_id_");
    if (idPos != JsString::npos && isElementStateKey(name.substr(idPos + 1))) {
        return true;
    }
    size_t end = name.size();
    while (end > 0 && name[end - 1] >= u'0' && name[end - 1] <= u'9') --end;
    if (end == name.size()) return false;
    const JsString head = name.substr(0, end);
    return endsWith(head, u"_node_") || endsWith(head, u"_chain_");
}
}  // namespace

void Pipeline::setUniform(const JsString& name, Value value) {
    // The particle state cap of the device.
    if ((name == u"stateSize" || startsWith(name, u"stateSize_node_") || startsWith(name, u"stateSize_id_")) &&
        value.is_number()) {
        const Value cap = jsv::member(backend_.capabilities(), u"maxStateSize");
        const double maxStateSize = jsv::truthy(cap) ? jsv::to_number(cap) : 2048;
        if (value.as_number() > maxStateSize) value = Value(maxStateSize);
    }
    // A volume atlas must fit the device's texture size.
    if (isVolumeSizeUniform(name) && value.is_number()) value = clampVolumeSize(value);

    const Value oldValue = jsv::member(globalUniforms_, name);
    jsv::set_plain(globalUniforms_.as_object(), name, value);
    ++globalUniformsVersion_;
    // The global no longer aliases the audio state's array.
    if (name == u"audioWaveform") waveformAliased_ = false;
    if (name == u"audioSpectrum") spectrumAliased_ = false;
    if (!waveformAliased_ && !spectrumAliased_) audioAlias_.reset();

    // The classic palette index expands into the uniforms its shaders read;
    // the index itself is kept too.
    if (name == u"palette" && value.is_number()) {
        const Value expanded = expand_palette_value(value);
        if (jsv::truthy(expanded)) {
            for (const auto& [uniform, expandedValue] : jsv::entries(expanded)) setUniform(uniform, expandedValue);
        }
    }

    // A scoped name targets one chain or particle pipeline.
    const bool isScoped = isScopedName(name);
    if (Array* list = passes()) {
        for (Value& pass : *list) {
            const Value uniforms = jsv::get(pass, u"uniforms");
            // Automation values the DSL set keep priority.
            if (uniforms.is_object() && uniforms.as_object().has(name)) {
                if (!boundValue(jsv::get(uniforms, name))) jsv::set_plain(pass.as_object()[u"uniforms"].as_object(), name, value);
            }
            // Shader uniforms fed from this parameter under another name.
            const Value aliases = jsv::get(pass, u"uniformAliases");
            if (jsv::truthy(aliases) && jsv::truthy(jsv::get(pass, u"uniforms"))) {
                for (const auto& [shaderName, globalName] : jsv::entries_strict(aliases)) {
                    if (!jsv::strict_equals(globalName, Value(name))) continue;
                    if (boundValue(jsv::get(jsv::get(pass, u"uniforms"), shaderName))) continue;
                    jsv::set_plain(pass.as_object()[u"uniforms"].as_object(), shaderName, value);
                }
            }
            const Value current = jsv::get(pass, u"uniforms");
            if (!isScoped && jsv::truthy(current)) {
                for (const JsString& key : jsv::keys(current)) {
                    if (!startsWith(key, (name + u"_node_").c_str()) &&
                        !startsWith(key, (name + u"_chain_").c_str()) &&
                        !startsWith(key, (name + u"_id_").c_str())) continue;
                    if (boundValue(jsv::get(jsv::get(pass, u"uniforms"), key))) continue;
                    jsv::set_plain(pass.as_object()[u"uniforms"].as_object(), key, value);
                    jsv::set_plain(globalUniforms_.as_object(), key, value);
                    ++globalUniformsVersion_;
                }
            }
        }
    }
    // _regenAsyncForUniform: the asyncInit overlays are host inputs (see the header).

    // Textures whose size reads this parameter, or a scoped variant of it.
    const Object* specs = textures();
    if (!jsv::strict_equals(oldValue, value) && specs) {
        bool affectsTextures = false;
        for (const JsString& texId : specs->keys()) {
            const Value& spec = *specs->find(texId);
            const Value width = jsv::get(spec, u"width");
            const Value height = jsv::get(spec, u"height");
            const Value depth = jsv::get(spec, u"depth");
            if (dimensionReferencesParam(width, name) || dimensionReferencesParam(height, name) ||
                (jsv::truthy(depth) && dimensionReferencesParam(depth, name)) ||
                dimensionReferencesScopedParam(width, name) || dimensionReferencesScopedParam(height, name) ||
                (jsv::truthy(depth) && dimensionReferencesScopedParam(depth, name))) {
                affectsTextures = true;
                break;
            }
        }
        if (affectsTextures) {
            // Scoped sizes live in the pass uniforms, which also take precedence.
            Object merged;
            jsv::spread_into(merged, globalUniforms_);
            jsv::spread_into(merged, collectDefaultUniforms());
            updateParameterTextures(Value(std::move(merged)));
        }
    }
}

void Pipeline::broadcastChainScopedParam(size_t sourcePass, const JsString& uniformName, const JsString& scopedName) {
    Array* list = passes();
    if (!list || sourcePass >= list->size()) return;
    Value& source = (*list)[sourcePass];
    const auto own = jsv::get_opt(source, u"uniforms");
    if (!own.is_object()) return;
    Value value = own.as_object().has(uniformName) ? jsv::get(own, uniformName) : Value();
    if (uniformName == u"volumeSize" && value.is_number()) {
        const Value clamped = clampVolumeSize(value);
        if (!jsv::strict_equals(clamped, value)) {
            value = clamped;
            // The source keeps what the chain gets.
            Object& sourceUniforms = source.as_object()[u"uniforms"].as_object();
            jsv::set_plain(sourceUniforms, uniformName, clamped);
            if (sourceUniforms.has(scopedName)) jsv::set_plain(sourceUniforms, scopedName, clamped);
        }
    }
    for (size_t i = 0; i < list->size(); ++i) {
        if (i == sourcePass) continue;
        Value& other = (*list)[i];
        const Value uniforms = jsv::get(other, u"uniforms");
        if (!uniforms.is_object() || !uniforms.as_object().has(scopedName)) continue;
        jsv::set_plain(other.as_object()[u"uniforms"].as_object(), scopedName, value);
        if (((uniformName == u"volumeSize" && jsv::truthy(jsv::get(other, u"inheritsVolumeSize"))) ||
             (uniformName == u"stateSize" && jsv::truthy(jsv::get(other, u"inheritsStateSize")))) &&
            uniforms.as_object().has(uniformName)) {
            jsv::set_plain(other.as_object()[u"uniforms"].as_object(), uniformName, value);
        }
    }
}

void Pipeline::setPassUniform(size_t pass, const JsString& name, Value value) {
    Array* list = passes();
    if (!list || pass >= list->size()) throw JsError(u"TypeError", u"Cannot read properties of undefined (reading 'uniforms')");
    const Value uniforms = jsv::get((*list)[pass], u"uniforms");
    if (!uniforms.is_object()) throw JsError(u"Error", u"pass uniforms other than an object are outside the port");
    jsv::set_plain((*list)[pass].as_object()[u"uniforms"].as_object(), name, std::move(value));
}

namespace {

// isAutomationControlled (renderer/canvas.js).
bool isAutomationControlled(const Value& value) {
    if (!jsv::truthy(value) || !(value.is_object() || value.is_array())) return false;
    if (jsv::truthy(jsv::member(value, u"_varRef"))) return true;
    Value type = jsv::member(value, u"type");
    if (!jsv::truthy(type)) {
        const Value ast = jsv::member(value, u"_ast");
        type = ast.is_undefined() || ast.is_null() ? Value() : jsv::member(ast, u"type");
    }
    return jsv::strict_equals(type, Value(u"Oscillator")) || jsv::strict_equals(type, Value(u"Midi")) ||
           jsv::strict_equals(type, Value(u"Audio"));
}

Value sliceIfArray(const Value& value) { return value.is_array() ? Value(Array(value.as_array())) : value; }

}  // namespace

void Pipeline::applyStepParameterValues(const Value& stepParameterValues,
                                        const std::function<Value(const JsString&)>& getEffect,
                                        const std::function<Value(const Value&, const Value&)>& convert) {
    if (!jsv::truthy(graph_) || !jsv::member(graph_, u"passes").is_array()) return;
    Array* list = passes();
    bool scopedParamChanged = false;
    for (size_t index = 0; index < list->size(); ++index) {
        if (!jsv::truthy((*list)[index])) continue;
        const Value stepIndex = jsv::member((*list)[index], u"stepIndex");
        if (stepIndex.is_undefined()) continue;
        const Value stepParams = jsv::member(stepParameterValues, u"step_" + jsv::to_string(stepIndex));
        if (!jsv::truthy(stepParams)) continue;
        const Value effectKey = jsv::member((*list)[index], u"effectKey");
        const Value effectDef = jsv::truthy(effectKey) && effectKey.is_string() ? getEffect(effectKey.as_string()) : Value::null();
        if (!jsv::truthy(effectDef) || !jsv::truthy(jsv::member(effectDef, u"globals"))) continue;
        const Value globals = jsv::member(effectDef, u"globals");
        // Uniforms colorModeUniform controls: the expander sets them from the surface.
        std::vector<Value> colorModeControlled;
        for (const Value& globalSpec : jsv::values(globals)) {
            const Value uniform = jsv::member(globalSpec, u"colorModeUniform");
            if (jsv::truthy(uniform)) colorModeControlled.push_back(uniform);
        }
        const auto controlled = [&](const Value& name) {
            for (const Value& v : colorModeControlled) {
                if (jsv::same_value_zero(v, name)) return true;
            }
            return false;
        };
        Value paletteExpansion;
        for (const auto& [paramName, value] : jsv::entries(stepParams)) {
            if (paramName == u"_skip") continue;
            if (isAutomationControlled(value)) continue;
            const Value spec = jsv::member(globals, paramName);
            if (!jsv::truthy(spec) || jsv::strict_equals(jsv::member(spec, u"type"), Value(u"surface"))) continue;
            if (isRuntimeIntegerFunction(value, spec, graph_)) continue;
            const Value specUniform = jsv::member(spec, u"uniform");
            const Value uniformName = jsv::truthy(specUniform) ? specUniform : Value(paramName);
            if (controlled(uniformName)) continue;
            Value& pass = (*list)[index];
            if (!jsv::truthy(jsv::member(pass, u"uniforms"))) continue;
            if (!jsv::in_operator(uniformName, jsv::member(pass, u"uniforms"))) {
                write_uniform_aliases(pass, paramName, uniformName, convert(value, spec));
                continue;
            }
            const JsString name = jsv::to_property_key(uniformName);
            // Consumer passes inherit volumeSize/stateSize from the upstream emitter.
            if ((name == u"volumeSize" && jsv::truthy(jsv::member(pass, u"inheritsVolumeSize"))) ||
                (name == u"stateSize" && jsv::truthy(jsv::member(pass, u"inheritsStateSize")))) continue;
            const Value converted = convert(value, spec);
            jsv::set_plain(pass.as_object()[u"uniforms"].as_object(), name, sliceIfArray(converted));
            write_uniform_aliases(pass, paramName, uniformName, converted);
            const Value scopedParams = jsv::member(pass, u"scopedParams");
            if (jsv::truthy(scopedParams) && jsv::truthy(jsv::member(scopedParams, name))) {
                const JsString scopedName = jsv::to_property_key(jsv::member(scopedParams, name));
                Object& uniforms = pass.as_object()[u"uniforms"].as_object();
                jsv::set_plain(uniforms, scopedName, jsv::member(Value(uniforms), name));
                scopedParamChanged = true;
                broadcastChainScopedParam(index, name, scopedName);
            }
            if (jsv::strict_equals(jsv::member(spec, u"type"), Value(u"palette"))) paletteExpansion = expand_palette_value(converted);
        }
        if (jsv::truthy(paletteExpansion)) {
            Value& pass = (*list)[index];
            for (const auto& [uName, uValue] : jsv::entries(paletteExpansion)) {
                if (jsv::in_operator(Value(uName), jsv::member(pass, u"uniforms"))) {
                    jsv::set_plain(pass.as_object()[u"uniforms"].as_object(), uName, sliceIfArray(uValue));
                }
            }
        }
    }
    if (scopedParamChanged) recreateTextures(collectDefaultUniforms());
}

void Pipeline::setMidiState(std::shared_ptr<const MidiState> midi) {
    midiState_ = std::move(midi);
    external_.midi = midiState_.get();
}

void Pipeline::setAudioState(std::shared_ptr<const AudioState> audio) {
    audioState_ = std::move(audio);
    external_.audio = audioState_.get();
}

// The audio captures the graph needs.

namespace {
// The audio() selector fields as the reference reads them.
Value member(const Value& value, const char16_t* key) { return jsv::member(value, key); }
bool isAudioConfig(const Value& value) {
    if (jsv::strict_equals(member(value, u"type"), Value(u"Audio"))) return true;
    const Value ast = member(value, u"_ast");
    return !ast.is_undefined() && !ast.is_null() && jsv::strict_equals(member(ast, u"type"), Value(u"Audio"));
}
Value audioSource(const Value& config) {
    const Value ast = member(config, u"_ast");
    const bool fromAst = !ast.is_undefined() && !ast.is_null() && jsv::strict_equals(member(ast, u"type"), Value(u"Audio"));
    return fromAst ? ast : config;
}
bool audioSelectorIntent(const Value& config) {
    const Value source = audioSource(config);
    for (const char16_t* field : {u"name", u"id", u"channel"}) if (!member(config, field).is_undefined()) return true;
    for (const char16_t* field : {u"name", u"id", u"channel"}) if (!member(source, field).is_undefined()) return true;
    return false;
}
bool validAudioSelector(const Value& config) {
    const Value source = audioSource(config);
    const Value name = member(config, u"name");
    const Value id = member(config, u"id");
    const Value channel = member(config, u"channel");
    if ((!member(source, u"name").is_undefined() && name.is_undefined()) ||
        (!member(source, u"id").is_undefined() && id.is_undefined()) ||
        (!member(source, u"channel").is_undefined() && channel.is_undefined())) {
        return false;
    }
    if (!name.is_undefined() && (!name.is_string() || name.as_string().empty())) return false;
    if (!id.is_undefined() && (!id.is_string() || id.as_string().empty() || !jsv::truthy(name))) return false;
    return channel.is_number() && std::trunc(channel.as_number()) == channel.as_number() && channel.as_number() >= 1 &&
           channel.as_number() <= 32;
}
bool isIntegerIn(const Value& value, double low, double high) {
    return value.is_number() && std::isfinite(value.as_number()) && std::trunc(value.as_number()) == value.as_number() &&
           value.as_number() >= low && value.as_number() <= high;
}
}  // namespace

Value Pipeline::getAudioInputRequirements() const {
    bool needsLegacy = false;
    bool needsLegacyRaw = false;
    Array selected;
    std::vector<JsString> selectedKeys;
    // The reference skips an object it has visited; a Value shares none, and
    // visiting one twice adds nothing, as requirements merge by key.
    std::function<void(const Value&)> visit = [&](const Value& value) {
        if (!jsv::truthy(value) || !(value.is_object() || value.is_array() || value.is_float32_array())) return;
        if (isAudioConfig(value)) {
            const bool hasSelectorIntent = audioSelectorIntent(value);
            const bool hasValidBand = !jsv::strict_equals(member(value, u"_invalid"), Value(true)) &&
                                      isIntegerIn(member(value, u"band"), 0, 4);
            if (!hasValidBand) return;
            // The bounds may be automation with captures of their own.
            visit(member(value, u"min"));
            visit(member(value, u"max"));
            const bool needsRaw = jsv::strict_equals(member(value, u"band"), Value(4.0));
            if (hasSelectorIntent && validAudioSelector(value)) {
                const Value id = member(value, u"id");
                const Value name = member(value, u"name");
                const Value channel = member(value, u"channel");
                Object requirement;
                requirement.set(u"id", id.is_string() && !id.as_string().empty() ? id : Value::null());
                requirement.set(u"name", name.is_undefined() || name.is_null() ? Value::null() : name);
                requirement.set(u"channel", channel.is_undefined() || channel.is_null() ? Value(1.0) : channel);
                requirement.set(u"needsRaw", Value(needsRaw));
                const JsString key = utf8_to_js(json::stringify(Value(Array{*requirement.find(u"id"), *requirement.find(u"name"), *requirement.find(u"channel")})));
                if (contains(selectedKeys, key)) {
                    for (Value& existing : selected) {
                        Object& entry = existing.as_object();
                        if (jsv::strict_equals(*entry.find(u"id"), *requirement.find(u"id")) &&
                            jsv::strict_equals(*entry.find(u"name"), *requirement.find(u"name")) &&
                            jsv::strict_equals(*entry.find(u"channel"), *requirement.find(u"channel"))) {
                            if (needsRaw) entry.set(u"needsRaw", Value(true));
                            break;
                        }
                    }
                } else {
                    selectedKeys.push_back(key);
                    selected.emplace_back(std::move(requirement));
                }
            } else if (!hasSelectorIntent) {
                needsLegacy = true;
                if (needsRaw) needsLegacyRaw = true;
            }
            return;
        }
        if (value.is_array()) {
            for (const Value& item : value.as_array()) visit(item);
            return;
        }
        if (value.is_float32_array()) return;
        for (const Value& item : jsv::values(value)) visit(item);
    };
    if (const Array* list = passes()) {
        for (const Value& pass : *list) {
            const Value effectKey = jsv::get(pass, u"effectKey");
            const EffectHooks* effect = jsv::truthy(effectKey) ? getEffect(effectKey) : nullptr;
            if (effect && contains(effect->tags, JsString(u"audio"))) needsLegacy = true;
            visit(jsv::get(pass, u"uniforms"));
        }
    }
    Object out;
    out.set(u"needsLegacy", Value(needsLegacy));
    out.set(u"needsLegacyRaw", Value(needsLegacyRaw));
    out.set(u"selected", Value(std::move(selected)));
    return Value(std::move(out));
}

// { param } or { screenDivide } naming the parameter.
bool Pipeline::dimensionReferencesParam(const Value& spec, const JsString& paramName) {
    if (!spec.is_object() && !spec.is_array() && !spec.is_float32_array()) return false;
    return jsv::strict_equals(jsv::get(spec, u"param"), Value(paramName)) ||
           jsv::strict_equals(jsv::get(spec, u"screenDivide"), Value(paramName));
}

// A param or screenDivide naming a _node_, _chain_, or _id_ variant of the parameter.
bool Pipeline::dimensionReferencesScopedParam(const Value& spec, const JsString& paramName) {
    if (!spec.is_object() && !spec.is_array() && !spec.is_float32_array()) return false;
    const Value param = jsv::get(spec, u"param");
    const Value screenDivide = jsv::get(spec, u"screenDivide");
    const Value ref = param.is_string() ? param : screenDivide.is_string() ? screenDivide : Value();
    if (!ref.is_string() || ref.as_string().empty()) return false;
    return startsWith(ref.as_string(), (paramName + u"_node_").c_str()) ||
           startsWith(ref.as_string(), (paramName + u"_chain_").c_str()) ||
           startsWith(ref.as_string(), (paramName + u"_id_").c_str());
}

}  // namespace libnoisemaker::backend
