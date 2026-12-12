#include "core/graph/compat.h"
#include "core/graph/expander.h"
#include "core/value/js_number.h"

#include "core/lang/effect_registry.h"
#include "core/catalog/catalog.h"
#include "core/catalog/legacy_1x.h"


#include <algorithm>
#include <cmath>
#include <iterator>
#include <optional>
#include <stdexcept>

namespace libnoisemaker {

namespace {

// ---------------------------------------------------------------------
// Small value helpers (reference/03 §1.1 ArgValue / §4.5 stringification)
// ---------------------------------------------------------------------

const JsSet<JsText>& textureArgKinds() {
    // TEXTURE_ARG_KINDS, expander.js line 6. NOT the abbreviated
    // "{temp,output,source,feedback,xyz,vel,rgba}" list reference/03 §4.8
    // itself writes out — the LIVE source's actual Set also has 'vol',
    // 'geo', and 'pipeline' (added by upstream commit ad984822, per TD's
    // expander.py header comment, independently corroborated by reading
    // expander.js directly: `new Set(['temp','output','source','feedback',
    // 'vol','geo','xyz','vel','rgba','pipeline'])`). Missing vol/geo/
    // pipeline here would leak a 3D generator's `source`/`geoSource` (or a
    // heightMap-style `{kind:'pipeline'}` synthesized default) into
    // pass.uniforms as a raw {kind,name} object.
    static const JsSet<JsText> kinds = {
        JsText(u"temp"), JsText(u"output"), JsText(u"source"),
        JsText(u"feedback"), JsText(u"vol"), JsText(u"geo"),
        JsText(u"xyz"), JsText(u"vel"), JsText(u"rgba"),
        JsText(u"pipeline"),
    };
    return kinds;
}

bool isTextureArg(const JsValue& arg) {
    if (!arg.isObject()) return false;
    return textureArgKinds().contains(arg.toObject().value(JsText(u"kind")).toString());
}

// `(isObjectArg && arg.value !== undefined) ? arg.value : arg` — every
// call site in expander.js resolves an arg this same way.
JsValue resolveArgValue(const JsValue& arg) {
    if (arg.isObject()) {
        const JsObject o = arg.toObject();
        if (o.contains(JsText(u"value"))) return o.value(JsText(u"value"));
    }
    return arg;
}

bool isMissing(const JsValue& v) { return v.isUndefined() || v.isNull(); }

// The expander's OWN local `resolveEnum` closure (expander.js lines
// 120-131) walks ONLY the fixed std-enum tree — `let node = stdEnums`,
// never the dynamic per-effect project/choices tree. This is deliberately
// narrower than Validator::resolveEnum (project-before-std); by the time a
// value reaches the expander, any per-effect `choices` member has ALREADY
// been resolved to its integer by the validator, so only fixed std paths
// (e.g. a `member`-typed global's STRING default like "oscKind.sine")
// remain to resolve here.
JsValue resolveEnumStd(const JsObject& stdTree, const JsText& path) {
    JsList parts;
    for (const auto& part : path.split(u'.', false)) parts.append(JsText(part));
    if (parts.isEmpty()) return JsValue(JsValue::Undefined);
    JsValue node = stdTree;
    for (const JsText& part : parts) {
        if (!node.isObject()) return JsValue(JsValue::Undefined);
        const JsObject obj = node.toObject();
        if (!obj.contains(part)) return JsValue(JsValue::Undefined);
        node = obj.value(part);
    }
    if (node.isObject()) {
        const JsObject leaf = node.toObject();
        if (leaf.contains(JsText(u"value"))) return leaf.value(JsText(u"value"));
    }
    return JsValue(JsValue::Undefined);
}

// def.type==='member' && typeof value==='string' -> try resolveEnumStd,
// keep original value if resolution fails (reference/03 §4.5/§4.7/§4.9).
JsValue resolveMemberIfNeeded(const JsObject& stdTree, const JsObject& def, JsValue value) {
    if (def.value(JsText(u"type")).toString() == JsText(u"member") && value.isString()) {
        const JsValue resolved = resolveEnumStd(stdTree, value.toString());
        if (!isMissing(resolved)) return resolved;
    }
    return value;
}

JsText jsStringOf(const JsValue& v) {
    if (v.isBool()) return v.toBool() ? JsText(u"true") : JsText(u"false");
    if (v.isDouble()) return js::numberToString(v.toDouble());
    if (v.isString()) return v.toString();
    if (v.isNull()) return JsText(u"null");
    if (v.isUndefined()) return JsText(u"undefined");
    if (v.raw().is_float32_array()) return v.toVariant();
    if (v.isObject()) return JsText(u"[object Object]");
    JsText result;
    const JsArray elements = v.toArray();
    for (std::size_t i = 0; i < elements.size(); ++i) {
        if (i) result.push_back(u',');
        if (!elements[i].isNull() && !elements[i].isUndefined()) result += jsStringOf(elements[i]);
    }
    return result;
}

// Ordered core objects preserve each effect definition's declaration order.
JsList orderedGlobalKeys(const EffectRegistry&, const JsText&, const JsObject& globals) {
    return globals.keys();
}

// One end of a vec3 parameter's range, per component: a finite number applies
// to all three. Empty when a component has no finite bound.
JsArray vec3Bound(const JsValue& bound) {
    auto finite = [](const JsValue& v) { return v.isDouble() && std::isfinite(v.toDouble()); };
    if (finite(bound)) return JsArray{bound, bound, bound};
    const JsArray components = bound.toArray();
    if (components.size() == 3 && std::all_of(components.begin(), components.end(), finite)) return components;
    return JsArray();
}

struct PassKeyOrder {
    JsList inputs;
    JsList outputs;
};

// /^global_(xyz|vel|rgba|points_trail|life_data|[a-z]+_base_color)$/: the
// pipeline's shared state and each behavior's global_<behavior>_base_color.
bool isParticleTexture(const JsText& name) {
    if (name == u"global_xyz" || name == u"global_vel" || name == u"global_rgba" ||
        name == u"global_points_trail" || name == u"global_life_data") {
        return true;
    }
    const JsText prefix(u"global_");
    const JsText suffix(u"_base_color");
    if (!name.startsWith(prefix) || !name.endsWith(suffix)) return false;
    const std::ptrdiff_t start = std::ssize(prefix);
    const std::ptrdiff_t end = std::ssize(name) - std::ssize(suffix);
    if (end <= start) return false;
    for (std::ptrdiff_t i = start; i < end; ++i) {
        if (name[i] < u'a' || name[i] > u'z') return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------
// Expander — per-expand() mutable state, mirroring the reference's
// per-plan local variables (expander.js `expand()`'s closure locals;
// TD's `_Expander` class fields, verified to be the same shape).
// ---------------------------------------------------------------------

namespace {

class Expander {
public:
    Expander(const EffectRegistry& registry, const JsObject& options,
             const Legacy1xEdition* legacyEdition = nullptr)
        : registry_(registry),
          shaderOverrides_(options.value(JsText(u"shaderOverrides")).toObject()),
          legacyEdition_(legacyEdition) {}

    ExpandResult run(const JsArray& plans, const JsValue& renderDirective, const JsValue& shadersPragma = JsValue(JsValue::Undefined)) {
        legacy1x_ = false;
        if (shadersPragma.isString()) {
            const JsText v = shadersPragma.toString();
            legacy1x_ = (v == JsText(u"1") || v.startsWith(JsText(u"1.")));
        }
        for (int planIndex = 0; planIndex < std::ssize(plans); ++planIndex) {
            expandPlan(plans.at(planIndex).toObject(), planIndex);
        }
        resolveVolumeHandoffs();
        ExpandResult result;
        if (!isMissing(renderDirective) && renderDirective.isString() && !renderDirective.toString().isEmpty()) {
            result.renderSurface = renderDirective;
        } else if (!lastWrittenSurface_.isEmpty()) {
            result.renderSurface = lastWrittenSurface_;
        } else {
            JsObject err;
            err.insert(JsText(u"message"),
                       JsText(u"No render surface specified and no write() found - add render(oN) or write(oN)"));
            errors_.append(err);
            result.renderSurface = JsValue(JsValue::Null);
        }
        result.passes = passes_;
        result.errors = errors_;
        result.programs = programs_;
        result.textureSpecs = textureSpecs_;
        result.mediaSteps = mediaSteps_;
        result.elementKeys = elementKeys_;
        result.stepStateKeys = stepStateKeys_;
        result.cooperatingBindings = cooperatingBindings_;
        return result;
    }

private:
    const EffectRegistry& registry_;
    JsObject shaderOverrides_;
    const Legacy1xEdition* legacyEdition_ = nullptr;
    JsVector<ExpandedPass> passes_;
    JsArray errors_;
    JsObject programs_;
    JsObject textureSpecs_;
    GraphMap<JsText, JsText> textureMap_;
    JsText lastWrittenSurface_;
    JsArray mediaSteps_;
    JsObject elementKeys_;
    JsObject stepStateKeys_;
    JsArray cooperatingBindings_;
    JsSet<JsText> mediaStepIds_;
    // Volume handoffs (reference expander): exported volume -> {param, value} of its
    // producer's sizing uniform; reader sizing scope -> {surface[, writer]}; exported
    // atlas -> source texture.
    GraphMap<JsText, JsObject> writtenVolumes_;
    GraphMap<JsText, JsObject> readVolumes_;
    GraphMap<JsText, JsText> exportedTextures_;
    JsText volumeSizeParam_;
    JsText currentVolumeSizeParam_;
    JsText stepVolumeSizeParam_;

    // per-plan state (reset in expandPlan)
    JsText currentInput_;
    JsText currentInput3d_;
    JsText currentInputGeo_;
    JsText currentInputXyz_;
    JsText currentInputVel_;
    JsText currentInputRgba_;
    JsValue lastInlineWriteTarget_ = JsValue(JsValue::Null);
    JsText currentParticlePipelineId_;
    JsText currentParticleHeightTex_;
    JsText currentParticleDiffuseTex_;
    int currentParticleFieldActive_ = 0;
    int currentParticleDiffuseActive_ = 0;
    JsObject pipelineUniforms_;
    JsText chainScopeId_;
    // Private-state scoping (reference expander.js collectGlobalTextureUsers):
    // global_ textures deliberately shared between effects in a chain, the
    // effects of the chain already seen, and the first node that claims each
    // chain-scoped sizing param.
    GraphMap<JsText, JsSet<JsText>> globalTextureUsers_;
    JsSet<JsText> seenEffects_;
    GraphMap<JsText, JsText> sizeParamOwners_;
    // 2.x state isolation and cooperating groups.
    bool legacy1x_ = false;
    bool currentCreatesParticleTextures_ = false;
    bool inheritsUpstreamVolumeSize_ = false;
    bool ownsVolumeSize_ = false;
    bool inheritsUpstreamStateSize_ = false;
    GraphMap<JsText, JsText> seenPrivateGlobals_;
    // The elements a shared binding names as its owner (reference null without one).
    struct GroupOwner {
        JsValue step = JsValue(JsValue::Null);
        JsValue op = JsValue(JsValue::Null);
        JsValue identity = JsValue(JsValue::Null);
        JsValue key = JsValue(JsValue::Null);
    };
    struct CooperatingGroup {
        JsText scopeId;
        GroupOwner owner;
        JsSet<JsText> resources;
    };
    struct GroupResource {
        JsText group;
        JsText role;
        JsValue resourceRole;
    };
    GraphMap<JsText, CooperatingGroup> chainCooperatingGroups_;
    GroupOwner currentParticleOwner_;
    // Per-step: the textures this effect's definition writes.
    JsSet<JsText> ownedTextures_;
    JsText instanceScopeId_;
    JsValue stepIdentity_ = JsValue(JsValue::Null);
    JsText stepStateKey_;
    JsText stepStateId_;
    // This step's entry of stepStateKeys_ and its keyed names for elementKeys_.
    JsObject stepOwnState_;
    JsObject stepShared_;
    JsObject stepElementState_;
    bool inlineBoundVolume_ = false;
    bool inlineBoundGeo_ = false;
    JsObject currentEffectDef_;
    JsObject currentStep_;
    JsObject currentStepArgs_;
    GraphMap<JsText, JsText> nodePrivateScopes_;
    GraphMap<JsText, JsText> inlineBoundInputs_;
    JsObject stepColorModeUniforms_;

    static JsText nodeIdOf(int temp) { return JsText(u"node_%1").arg(temp); }

    // The instance identity of a step with an `_id:`, or null. Inside a part it
    // holds the key names of the enclosing `use` sites. A duplicate `_id:`
    // keeps its position key.
    static JsValue stepElementIdentity(const JsObject& step, const JsObject& stepArgs) {
        const JsValue id = stepArgs.value(JsText(u"_id"));
        if (!id.isString() || step.value(JsText(u"idDuplicate")).toBool(false)) return JsValue(JsValue::Null);
        const JsValue scope = step.value(JsText(u"idScope"));
        if (scope.isString() && !scope.toString().isEmpty()) return scope.toString() + u'/' + id.toString();
        return id;
    }

    // The key an identity gives its element's state: the identity and the
    // resolved op, so a replacement effect under the same id gets new state.
    static JsText elementStateKey(const JsValue& identity, const JsText& effectName) {
        return identity.isString() ? JsText(JsText(u"id_") + identity.toString() + u'@' + effectName) : JsText();
    }

    // Each element's own state names, keyed or by position, for a host that
    // moves an element's state as it names it.
    void recordState(const JsText& name, const JsText& keyed, bool own) {
        if (own) stepOwnState_.insert(name, keyed);
        if (!stepStateKey_.isEmpty() && keyed.find(stepStateKey_) != JsText::npos) stepElementState_.insert(name, keyed);
    }

    void recordSharedBinding(const JsText& texName, const GroupResource& resource, const GroupOwner& owner,
                             const JsText& virtualTexId) {
        if (stepShared_.contains(texName)) return;
        JsObject entry;
        entry.insert(JsText(u"step"), currentStep_.value(JsText(u"temp")));
        entry.insert(JsText(u"op"), currentStep_.value(JsText(u"op")));
        entry.insert(JsText(u"identity"), stepIdentity_);
        entry.insert(JsText(u"group"), resource.group);
        entry.insert(JsText(u"role"), resource.role);
        entry.insert(JsText(u"resource"), texName);
        entry.insert(JsText(u"resourceRole"), resource.resourceRole);
        entry.insert(JsText(u"ownerStep"), owner.step);
        entry.insert(JsText(u"ownerOp"), owner.op);
        entry.insert(JsText(u"ownerIdentity"), owner.identity);
        entry.insert(JsText(u"ownerKey"), owner.key);
        entry.insert(JsText(u"key"), virtualTexId);
        stepShared_.insert(texName, entry);
        cooperatingBindings_.append(entry);
    }

    static bool isGroupOwnerRole(const JsText& role) {
        return role == JsText(u"owner") || role == JsText(u"writer") || role == JsText(u"host-filled");
    }

    static bool isLegacyMeshGlobal(const JsText& name) {
        if (!name.startsWith(JsText(u"global_mesh"))) return false;
        const std::size_t prefixLen = 11;
        if (name.size() <= prefixLen + 1) return false;
        const char16_t slot = name[prefixLen];
        if (slot < u'0' || slot > u'7') return false;
        const JsText suffix = name.substr(prefixLen + 1);
        return suffix == JsText(u"_positions") || suffix == JsText(u"_normals");
    }

    static JsArray cooperatingGroupsForEffect(const JsObject& effectDef) {
        const JsValue explicitVal = effectDef.value(JsText(u"cooperatingGroups"));
        if (explicitVal.isArray()) return explicitVal.toArray();
        // Legacy 1.x fallback applies only to definitions predating v2 metadata in points/render.
        if (!effectDef.value(JsText(u"tiling")).isUndefined()
            || !effectDef.value(JsText(u"loopLevel")).isUndefined()
            || !effectDef.value(JsText(u"format")).isUndefined()) {
            return JsArray();
        }
        const JsText ns = effectDef.value(JsText(u"namespace")).toString();
        if (ns != JsText(u"points") && ns != JsText(u"render")) {
            return JsArray();
        }

        JsSet<JsText> readGlobals;
        JsSet<JsText> writeGlobals;
        const JsObject textures = effectDef.value(JsText(u"textures")).toObject();
        for (auto it = textures.constBegin(); it != textures.constEnd(); ++it) {
            if (it.key().startsWith(JsText(u"global_"))) writeGlobals.insert(it.key());
        }
        for (const char16_t* outField : {u"outputXyz", u"outputVel", u"outputRgba"}) {
            const JsValue v = effectDef.value(JsText(outField));
            if (v.isString() && v.toString().startsWith(JsText(u"global_"))) {
                writeGlobals.insert(v.toString());
            }
        }
        for (const JsValue& passVal : effectDef.value(JsText(u"passes")).toArray()) {
            if (!passVal.isObject()) continue;
            const JsObject passObj = passVal.toObject();
            const JsObject inputs = passObj.value(JsText(u"inputs")).toObject();
            for (auto it = inputs.constBegin(); it != inputs.constEnd(); ++it) {
                if (it.value().isString() && it.value().toString().startsWith(JsText(u"global_"))) {
                    readGlobals.insert(it.value().toString());
                }
            }
            const JsObject outputs = passObj.value(JsText(u"outputs")).toObject();
            for (auto it = outputs.constBegin(); it != outputs.constEnd(); ++it) {
                if (it.value().isString() && it.value().toString().startsWith(JsText(u"global_"))) {
                    writeGlobals.insert(it.value().toString());
                }
            }
        }

        JsSet<JsText> allGlobals = readGlobals;
        for (const JsText& g : writeGlobals) allGlobals.insert(g);

        JsArray groups;

        // particles: only global_xyz, global_vel, global_rgba (NOT global_points_trail / global_*_base_color).
        JsObject particleRes;
        bool particleHasWrite = false;
        for (const char16_t* pname : {u"global_xyz", u"global_vel", u"global_rgba"}) {
            const JsText name(pname);
            if (!allGlobals.contains(name)) continue;
            const bool r = readGlobals.contains(name);
            const bool w = writeGlobals.contains(name);
            if (w) particleHasWrite = true;
            particleRes.insert(name, (r && w) ? JsText(u"read-write") : (w ? JsText(u"write") : JsText(u"read")));
        }
        if (!particleRes.isEmpty()) {
            const bool isOwner = textures.contains(JsText(u"global_xyz"));
            JsObject entry;
            entry.insert(JsText(u"group"), JsText(u"particles"));
            entry.insert(JsText(u"role"), isOwner ? JsText(u"owner")
                                                  : (particleHasWrite ? JsText(u"reader-writer") : JsText(u"reader")));
            entry.insert(JsText(u"resources"), particleRes);
            groups.append(entry);
        }

        if (allGlobals.contains(JsText(u"global_accum"))) {
            const bool r = readGlobals.contains(JsText(u"global_accum"));
            const bool w = writeGlobals.contains(JsText(u"global_accum"));
            JsObject loopRes;
            loopRes.insert(JsText(u"global_accum"),
                           (r && w) ? JsText(u"read-write") : (w ? JsText(u"write") : JsText(u"read")));
            JsObject entry;
            entry.insert(JsText(u"group"), JsText(u"loop"));
            entry.insert(JsText(u"role"), w ? (r ? JsText(u"reader-writer") : JsText(u"writer")) : JsText(u"reader"));
            entry.insert(JsText(u"resources"), loopRes);
            groups.append(entry);
        }

        JsObject meshRes;
        const bool isExternalMesh = effectDef.value(JsText(u"externalMesh")).isString()
            && !effectDef.value(JsText(u"externalMesh")).toString().isEmpty();
        for (const JsText& name : allGlobals) {
            if (isLegacyMeshGlobal(name)) {
                meshRes.insert(name, isExternalMesh ? JsText(u"host-filled") : JsText(u"read"));
            }
        }
        if (!meshRes.isEmpty()) {
            JsObject entry;
            entry.insert(JsText(u"group"), JsText(u"mesh"));
            entry.insert(JsText(u"role"), isExternalMesh ? JsText(u"host-filled") : JsText(u"reader"));
            entry.insert(JsText(u"resources"), meshRes);
            groups.append(entry);
        }

        return groups;
    }

    static std::optional<GroupResource> findCooperatingGroupResource(const JsObject& effectDef, const JsText& texName) {
        for (const JsValue& entryVal : cooperatingGroupsForEffect(effectDef)) {
            if (!entryVal.isObject()) continue;
            const JsObject entry = entryVal.toObject();
            const JsValue resourcesVal = entry.value(JsText(u"resources"));
            if (resourcesVal.isObject() && resourcesVal.toObject().contains(texName)) {
                return GroupResource{entry.value(JsText(u"group")).toString(), entry.value(JsText(u"role")).toString(),
                                     resourcesVal.toObject().value(texName)};
            }
        }
        return std::nullopt;
    }

    // Each group's scope in this chain (the particles group is scoped by its
    // emitter). Its first owner with an `_id:` keys the shared state.
    void collectChainCooperatingGroups(const JsArray& chain) {
        chainCooperatingGroups_.clear();
        for (const JsValue& stepValue : chain) {
            const JsObject step = stepValue.toObject();
            if (step.value(JsText(u"builtin")).toBool(false)) continue;
            const JsObject stepArgs = step.value(JsText(u"args")).toObject();
            if (stepArgs.value(JsText(u"_skip")).toBool(false)) continue;
            const JsText op = step.value(JsText(u"op")).toString();
            if (!registry_.hasEffect(op)) continue;
            const JsArray groups = cooperatingGroupsForEffect(registry_.getEffect(op));
            if (groups.isEmpty()) continue;
            const JsValue identity = stepElementIdentity(step, stepArgs);
            const JsText stateKey = elementStateKey(identity, op);
            for (const JsValue& entryVal : groups) {
                if (!entryVal.isObject()) continue;
                const JsObject entry = entryVal.toObject();
                const JsText group = entry.value(JsText(u"group")).toString();
                if (group == JsText(u"particles")) continue;
                const bool isOwner = isGroupOwnerRole(entry.value(JsText(u"role")).toString());
                if (!chainCooperatingGroups_.contains(group)) chainCooperatingGroups_.insert(group, {chainScopeId_, {}, {}});
                CooperatingGroup& info = chainCooperatingGroups_[group];
                for (const JsText& resource : entry.value(JsText(u"resources")).toObject().keys()) {
                    info.resources.insert(resource);
                }
                if (!isOwner || !info.owner.step.isNull()) continue;
                if (!stateKey.isEmpty()) info.scopeId = stateKey;
                info.owner = {step.value(JsText(u"temp")), op, identity,
                              stateKey.isEmpty() ? JsValue(JsValue::Null) : JsValue(stateKey)};
            }
        }
    }

    // Find globals deliberately shared by different effects in a chain
    // (reference expander.js collectGlobalTextureUsers): every global_-
    // prefixed reference an effect definition names, mapped to the set of
    // distinct effects naming it.
    GraphMap<JsText, JsSet<JsText>> collectGlobalTextureUsers(const JsArray& chain) const {
        GraphMap<JsText, JsSet<JsText>> users;
        JsSet<JsText> effects;
        for (const JsValue& stepValue : chain) {
            const JsObject step = stepValue.toObject();
            if (step.value(JsText(u"builtin")).toBool(false)) continue;
            const JsObject stepArgs = step.value(JsText(u"args")).toObject();
            const JsValue skip = stepArgs.value(JsText(u"_skip"));
            if (skip.isBool() && skip.toBool()) continue;
            const JsText op = step.value(JsText(u"op")).toString();
            if (!registry_.hasEffect(op)) continue;
            if (!effects.insert(op).second) continue;
            const JsObject effectDef = registry_.getEffect(op);
            JsVector<JsValue> refs;
            for (const JsText& name : effectDef.value(JsText(u"textures")).toObject().keys()) refs.append(JsValue(name));
            for (const JsText& name : effectDef.value(JsText(u"textures3d")).toObject().keys()) refs.append(JsValue(name));
            const JsObject globals = effectDef.value(JsText(u"globals")).toObject();
            for (auto it = globals.constBegin(); it != globals.constEnd(); ++it) {
                refs.append(it.value().toObject().value(JsText(u"default")));
            }
            for (const JsText& field : {JsText(u"outputTex"), JsText(u"outputTex3d"), JsText(u"outputGeo"),
                                       JsText(u"outputXyz"), JsText(u"outputVel"), JsText(u"outputRgba")}) {
                refs.append(effectDef.value(field));
            }
            for (const JsValue& passValue : effectDef.value(JsText(u"passes")).toArray()) {
                const JsObject pass = passValue.toObject();
                for (const JsText& section : {JsText(u"inputs"), JsText(u"outputs")}) {
                    const JsObject names = pass.value(section).toObject();
                    for (auto it = names.constBegin(); it != names.constEnd(); ++it) refs.append(it.value());
                }
            }
            for (const JsValue& ref : refs) {
                if (!ref.isString()) continue;
                const JsText name = ref.toString();
                if (!name.startsWith(JsText(u"global_"))) continue;
                users[name].insert(op);
            }
        }
        return users;
    }

    // A global_ texture that only one effect in the chain names, and that the
    // effect writes, is private state; textures different effects share (the
    // loop accumulator, mesh buffers) and read-only external uploads keep the
    // chain scope (reference expander.js isPrivateGlobal).
    bool isPrivateGlobal(const JsText& texName) const {
        if (legacy1x_) {
            return ownedTextures_.contains(texName) && globalTextureUsers_.contains(texName)
                && globalTextureUsers_.value(texName).size() == 1;
        }
        return !findCooperatingGroupResource(currentEffectDef_, texName);
    }

    JsText resolvePrivateGlobalScope(const JsText& texName, const JsText& nodeId) {
        if (!stepStateKey_.isEmpty()) return stepStateKey_;
        if (nodePrivateScopes_.contains(texName)) return nodePrivateScopes_.value(texName);
        JsText scope;
        if (!seenPrivateGlobals_.contains(texName) || seenPrivateGlobals_.value(texName) == nodeId) {
            seenPrivateGlobals_.insert(texName, nodeId);
            scope = chainScopeId_;
        } else {
            scope = chainScopeId_ + u'_' + nodeId;
        }
        nodePrivateScopes_.insert(texName, scope);
        return scope;
    }

    // The first node to size private state from a param keeps the legacy
    // chain-scoped name; any other node, of the same or another effect, gets
    // its own (reference expander.js claimSizeParam). Inherited dimensions
    // bypass the claim.
    JsText claimSizeParam(const JsText& scopedParam, bool isPrivate, const JsText& nodeId) {
        const auto owner = sizeParamOwners_.find(scopedParam);
        const bool claimed = owner != sizeParamOwners_.end();
        if (!claimed) sizeParamOwners_.insert(scopedParam, nodeId);
        return isPrivate && claimed && owner.value() != nodeId
                   ? JsText(scopedParam + u'_' + nodeId) : scopedParam;
    }

    JsObject resolveVolume(const JsText& param, JsSet<JsText>& visited) const {
        if (visited.contains(param)) return {};
        visited.insert(param);
        JsObject writer;
        if (readVolumes_.contains(param)) {
            const JsObject read = readVolumes_.value(param);
            writer = read.value(JsText(u"writer")).toObject();
            if (writer.isEmpty()) writer = writtenVolumes_.value(read.value(JsText(u"surface")).toString());
        }
        if (writer.isEmpty() || writer.value(JsText(u"param")).toString() == param) return {};
        const JsObject deeper = resolveVolume(writer.value(JsText(u"param")).toString(), visited);
        return deeper.isEmpty() ? writer : deeper;
    }

    void resolveExport(const JsText& id, JsSet<JsText>& visited) {
        if (visited.contains(id)) return;
        visited.insert(id);
        const JsText source = exportedTextures_.value(id);
        if (source.isEmpty() || source == id) return;
        resolveExport(source, visited);
        if (textureSpecs_.contains(source)) textureSpecs_.insert(id, textureSpecs_.value(source));
    }

    // Follow volume handoffs after expansion so ordering and re-export do not change atlas
    // dimensions. Cycles without a producer retain their defaults.
    void resolveVolumeHandoffs() {
        GraphMap<JsText, JsObject> resolved;
        for (auto it = readVolumes_.cbegin(); it != readVolumes_.cend(); ++it) {
            JsSet<JsText> visited;
            const JsObject source = resolveVolume(it.key(), visited);
            if (!source.isEmpty()) resolved.insert(it.key(), source);
        }
        for (const JsText& id : exportedTextures_.keys()) {
            JsSet<JsText> visited;
            resolveExport(id, visited);
        }
        for (const JsText& key : textureSpecs_.keys()) {
            JsObject spec = textureSpecs_.value(key).toObject();
            bool changed = false;
            for (const JsText& axis : {JsText(u"width"), JsText(u"height"), JsText(u"depth")}) {
                JsObject dim = spec.value(axis).toObject();
                const JsText param = dim.value(JsText(u"param")).toString();
                if (dim.isEmpty() || !resolved.contains(param)) continue;
                dim.insert(JsText(u"param"), resolved.value(param).value(JsText(u"param")));
                spec.insert(axis, dim);
                changed = true;
            }
            if (changed) textureSpecs_.insert(key, spec);
        }
        for (ExpandedPass& pass : passes_) {
            for (auto it = resolved.cbegin(); it != resolved.cend(); ++it) {
                if (!pass.uniforms.contains(it.key())) continue;
                const JsObject& source = it.value();
                pass.uniforms.remove(it.key());
                pass.uniforms.insert(source.value(JsText(u"param")).toString(), source.value(JsText(u"value")));
                pass.uniforms.insert(JsText(u"volumeSize"), source.value(JsText(u"value")));
                if (pass.scopedParams.value(JsText(u"volumeSize")).toString() == it.key()) {
                    pass.scopedParams.insert(JsText(u"volumeSize"), source.value(JsText(u"param")));
                }
            }
        }
    }

    void ensureBlitProgram() {
        if (programs_.contains(JsText(u"blit"))) return;
        JsObject blit;
        blit.insert(JsText(u"fragment"), JsText(uR"NM(#version 300 es
            precision highp float;
            in vec2 v_texCoord;
            uniform sampler2D src;
            out vec4 fragColor;
            void main() {
                fragColor = texture(src, v_texCoord);
            })NM"));
        blit.insert(JsText(u"wgsl"), JsText(uR"NM(
            struct FragmentInput {
                @builtin(position) position: vec4<f32>,
                @location(0) uv: vec2<f32>,
            }

            @group(0) @binding(0) var src: texture_2d<f32>;
            @group(0) @binding(1) var srcSampler: sampler;

            @fragment
            fn main(in: FragmentInput) -> @location(0) vec4<f32> {
                let uv = vec2<f32>(in.uv.x, 1.0 - in.uv.y);
                return textureSample(src, srcSampler, uv);
            }
        )NM"));
        blit.insert(JsText(u"fragmentEntryPoint"), JsText(u"main"));
        programs_.insert(JsText(u"blit"), blit);
    }

    void registerPassthrough(const JsText& nodeId) {
        if (!currentInput_.isEmpty()) textureMap_.insert(nodeId + JsText(u"_out"), currentInput_);
        if (!currentInput3d_.isEmpty()) textureMap_.insert(nodeId + JsText(u"_out3d"), currentInput3d_);
        if (!currentInputGeo_.isEmpty()) textureMap_.insert(nodeId + JsText(u"_outGeo"), currentInputGeo_);
        if (!currentInputXyz_.isEmpty()) textureMap_.insert(nodeId + JsText(u"_outXyz"), currentInputXyz_);
        if (!currentInputVel_.isEmpty()) textureMap_.insert(nodeId + JsText(u"_outVel"), currentInputVel_);
        if (!currentInputRgba_.isEmpty()) textureMap_.insert(nodeId + JsText(u"_outRgba"), currentInputRgba_);
    }

    JsText scopeParticleTex(const JsText& texName) const {
        if (currentParticlePipelineId_.isEmpty()) return texName;
        if (isParticleTexture(texName)) return texName + u'_' + currentParticlePipelineId_;
        return texName;
    }

    bool isParticleForwardedFlag(const JsText& globalName, const JsText& uniformName) const {
        return !currentParticlePipelineId_.isEmpty()
            && ((globalName == JsText(u"heightTex") && uniformName == JsText(u"fieldActive"))
                || (globalName == JsText(u"diffuseTex") && uniformName == JsText(u"diffuseActive")));
    }

    bool isExplicitSurfaceArg(const JsText& paramName) const {
        if (inlineBoundInputs_.contains(paramName)) return true;
        if (!currentStepArgs_.contains(paramName)) return false;
        const JsObject rawKw = currentStep_.value(JsText(u"rawKwargs")).toObject();
        if (rawKw.contains(paramName)) return true;
        const JsObject aliases = currentEffectDef_.value(JsText(u"paramAliases")).toObject();
        for (auto it = aliases.constBegin(); it != aliases.constEnd(); ++it) {
            if (it.value().toString() == paramName && rawKw.contains(it.key())) return true;
        }
        const JsObject globalDef = currentEffectDef_.value(JsText(u"globals")).toObject()
                                       .value(paramName).toObject();
        const JsValue arg = currentStepArgs_.value(paramName);
        const JsText defVal = globalDef.value(JsText(u"default")).toString();
        auto argName = [&]() -> JsText {
            if (arg.isString()) return arg.toString();
            if (arg.isObject()) return arg.toObject().value(JsText(u"name")).toString();
            return JsText();
        };
        if (defVal == JsText(u"none")) {
            return argName() != JsText(u"none");
        }
        if (defVal == JsText(u"inputTex") || defVal == JsText(u"inputColor")) {
            const bool isPipelineDefault = (arg.isString() && arg.toString() == defVal)
                || (arg.isObject() && arg.toObject().value(JsText(u"kind")).toString() == JsText(u"pipeline")
                    && arg.toObject().value(JsText(u"name")).toString() == defVal);
            return !isPipelineDefault;
        }
        return true;
    }

    bool shouldInheritParticleSurface(const JsText& paramName) const {
        if (currentParticlePipelineId_.isEmpty() || currentCreatesParticleTextures_) return false;
        if (paramName != JsText(u"heightTex") && paramName != JsText(u"diffuseTex")) return false;
        const JsObject gdef = currentEffectDef_.value(JsText(u"globals")).toObject()
                                  .value(paramName).toObject();
        return gdef.value(JsText(u"type")).toString() == JsText(u"surface")
            && !isExplicitSurfaceArg(paramName);
    }

    JsText resolveSurfaceArgValue(const JsValue& arg) const {
        if (arg.isNull() || arg.isUndefined()) return JsText();
        if (arg.isObject()) {
            const JsObject a = arg.toObject();
            const JsText kind = a.value(JsText(u"kind")).toString();
            const JsText name = a.value(JsText(u"name")).toString();
            if (kind == JsText(u"temp")) {
                return textureMap_.value(nodeIdOf(a.value(JsText(u"index")).toInt()) + JsText(u"_out"));
            }
            if (kind == JsText(u"pipeline")
                && (name == JsText(u"inputTex") || name == JsText(u"inputColor"))) {
                return !currentInput_.isEmpty() ? currentInput_ : name;
            }
            if (kind == JsText(u"output") || kind == JsText(u"source")
                || kind == JsText(u"vol") || kind == JsText(u"geo")
                || kind == JsText(u"xyz") || kind == JsText(u"vel")
                || kind == JsText(u"rgba")) {
                return name == JsText(u"none") ? JsText() : (JsText(u"global_") + name);
            }
            return JsText();
        }
        if (arg.isString()) {
            const JsText s = arg.toString();
            return s == JsText(u"none") ? JsText() : resolveGlobalSurfaceRef(s);
        }
        return JsText();
    }

    JsText scopeChainTex(const JsText& texName, const JsText& nodeId = JsText()) {
        if (legacy1x_) {
            const JsText particleResult = scopeParticleTex(texName);
            if (particleResult != texName) return particleResult;
            if (texName.startsWith(JsText(u"global_"))) {
                return texName + u'_' + (isPrivateGlobal(texName) ? instanceScopeId_ : chainScopeId_);
            }
            return texName;
        }
        if (!texName.startsWith(JsText(u"global_"))) return texName;
        if (const auto resource = findCooperatingGroupResource(currentEffectDef_, texName)) {
            if (resource->group == JsText(u"particles")) {
                const bool inPipeline = !currentParticlePipelineId_.isEmpty();
                const JsText virtualTexId = texName + u'_'
                    + (inPipeline ? currentParticlePipelineId_ : resolvePrivateGlobalScope(texName, nodeId));
                const bool isOwner = resource->role == JsText(u"owner") || currentCreatesParticleTextures_ || !inPipeline;
                recordState(texName, virtualTexId, isOwner);
                if (!isOwner) recordSharedBinding(texName, *resource, currentParticleOwner_, virtualTexId);
                return virtualTexId;
            }
            const CooperatingGroup info = chainCooperatingGroups_.value(resource->group);
            const JsText virtualTexId = texName + u'_' + (info.scopeId.isEmpty() ? chainScopeId_ : info.scopeId);
            const bool isOwner = isGroupOwnerRole(resource->role);
            recordState(texName, virtualTexId, isOwner);
            if (!isOwner) recordSharedBinding(texName, *resource, info.owner, virtualTexId);
            return virtualTexId;
        }
        const JsText virtualTexId = texName + u'_' + resolvePrivateGlobalScope(texName, nodeId);
        recordState(texName, virtualTexId, true);
        return virtualTexId;
    }

    ExpandedPass makeBlit(const JsText& id, const JsText& src, const JsText& dst,
                           const JsText& nodeId, int stepTemp, bool hasNodeId) {
        ExpandedPass p;
        p.id = id;
        p.isBlit = true;
        p.program = JsText(u"blit");
        p.inputs.append({JsText(u"src"), src});
        p.outputs.append({JsText(u"color"), dst});
        p.uniforms = JsObject();
        if (hasNodeId) {
            p.nodeId = nodeId;
            p.stepIndex = stepTemp;
        }
        return p;
    }

    void expandPlan(const JsObject& plan, int planIndex) {
        // Branch, Break, Continue and Return plans have no chain. The parser
        // and validator accept them, but the runtime does not execute them:
        // the reference records this error and skips the plan.
        if (!plan.value(JsText(u"chain")).isArray()) {
            static const std::unordered_map<JsString, JsString> keywords = {
                {JsText(u"Branch"), JsText(u"if")},   {JsText(u"Break"), JsText(u"break")},
                {JsText(u"Continue"), JsText(u"continue")}, {JsText(u"Return"), JsText(u"return")},
            };
            const JsText type = plan.value(JsText(u"type")).toString();
            const auto keyword = keywords.find(type);
            JsObject err;
            err.insert(JsText(u"message"), JsText(u"The runtime does not yet execute control flow ('%1')")
                                              .arg(keyword != keywords.end() ? keyword->second : type));
            errors_.append(err);
            return;
        }
        currentInput_.clear();
        currentInput3d_.clear();
        currentInputGeo_.clear();
        currentInputXyz_.clear();
        currentInputVel_.clear();
        currentInputRgba_.clear();
        lastInlineWriteTarget_ = JsValue(JsValue::Null);
        currentParticlePipelineId_.clear();
        currentParticleOwner_ = {};
        currentParticleHeightTex_.clear();
        currentParticleDiffuseTex_.clear();
        currentParticleFieldActive_ = 0;
        currentParticleDiffuseActive_ = 0;
        pipelineUniforms_ = JsObject();
        chainScopeId_ = JsText(u"chain_%1").arg(planIndex);
        volumeSizeParam_ = JsText(u"volumeSize_") + chainScopeId_;
        currentVolumeSizeParam_ = volumeSizeParam_;
        stepVolumeSizeParam_ = volumeSizeParam_;

        const JsArray chain = plan.value(JsText(u"chain")).toArray();
        globalTextureUsers_ = collectGlobalTextureUsers(chain);
        seenEffects_.clear();
        sizeParamOwners_.clear();
        seenPrivateGlobals_.clear();
        if (legacy1x_) chainCooperatingGroups_.clear();
        else collectChainCooperatingGroups(chain);
        // A group scoped by the chain holds its resources' chain-scoped names.
        for (auto it = chainCooperatingGroups_.constBegin(); it != chainCooperatingGroups_.constEnd(); ++it) {
            if (it.value().scopeId != chainScopeId_) continue;
            for (const JsText& resource : it.value().resources) {
                seenPrivateGlobals_.insert(resource, JsText(u"group:") + it.key());
            }
        }
        for (int stepPos = 0; stepPos < std::ssize(chain); ++stepPos) {
            const JsObject step = chain.at(stepPos).toObject();
            const bool builtin = step.value(JsText(u"builtin")).toBool(false);
            const JsText op = step.value(JsText(u"op")).toString();
            const JsObject stepArgs = step.value(JsText(u"args")).toObject();
            const int temp = step.value(JsText(u"temp")).toInt();
            const JsText nodeId = nodeIdOf(temp);

            if (builtin && op == JsText(u"_read")) {
                const JsValue tex = stepArgs.value(JsText(u"tex"));
                if (tex.isObject() && tex.toObject().value(JsText(u"kind")).toString() == JsText(u"output")) {
                    currentInput_ = JsText(u"global_") + tex.toObject().value(JsText(u"name")).toString();
                }
                textureMap_.insert(nodeId + JsText(u"_out"), currentInput_);
                continue;
            }
            if (builtin && op == JsText(u"_read3d")) {
                const JsValue tex3d = stepArgs.value(JsText(u"tex3d"));
                const JsValue geo = stepArgs.value(JsText(u"geo"));
                if (tex3d.isObject()) {
                    const JsObject t = tex3d.toObject();
                    const JsText kind = t.value(JsText(u"kind")).toString();
                    const JsText type = t.value(JsText(u"type")).toString();
                    if (kind == JsText(u"vol") || type == JsText(u"VolRef")) {
                        currentInput3d_ = JsText(u"global_") + t.value(JsText(u"name")).toString();
                    } else {
                        const JsValue nameVal = t.value(JsText(u"name"));
                        currentInput3d_ = nameVal.isString() ? nameVal.toString() : JsText();
                    }
                }
                if (geo.isObject()) {
                    const JsObject g = geo.toObject();
                    const JsText kind = g.value(JsText(u"kind")).toString();
                    const JsText type = g.value(JsText(u"type")).toString();
                    if (kind == JsText(u"geo") || type == JsText(u"GeoRef")) {
                        currentInputGeo_ = JsText(u"global_") + g.value(JsText(u"name")).toString();
                    } else {
                        const JsValue nameVal = g.value(JsText(u"name"));
                        currentInputGeo_ = nameVal.isString() ? nameVal.toString() : JsText();
                    }
                }
                // Resolve the producer scope after all plans have been expanded: readers may
                // precede writers to consume the previous frame. Preserve the writer visible
                // at this read; a later filter may rewrite the surface without owning its size.
                if (!currentInput3d_.isEmpty()) {
                    JsObject read;
                    read.insert(JsText(u"surface"), currentInput3d_);
                    JsValue size = 64;
                    if (writtenVolumes_.contains(currentInput3d_)) {
                        const JsObject writer = writtenVolumes_.value(currentInput3d_);
                        read.insert(JsText(u"writer"), writer);
                        size = writer.value(JsText(u"value"));
                    }
                    currentVolumeSizeParam_ = volumeSizeParam_;
                    readVolumes_.insert(volumeSizeParam_, read);
                    pipelineUniforms_.insert(JsText(u"volumeSize"), size);
                    pipelineUniforms_.insert(volumeSizeParam_, size);
                }
                if (!currentInput3d_.isEmpty()) textureMap_.insert(nodeId + JsText(u"_out3d"), currentInput3d_);
                if (!currentInputGeo_.isEmpty()) textureMap_.insert(nodeId + JsText(u"_outGeo"), currentInputGeo_);
                continue;
            }
            if (builtin && op == JsText(u"_write")) {
                const JsValue tex = stepArgs.value(JsText(u"tex"));
                if (tex.isObject() && !currentInput_.isEmpty()) {
                    const JsObject t = tex.toObject();
                    const JsText name = t.value(JsText(u"name")).toString();
                    if (name != JsText(u"none")) {
                        const JsText target = JsText(u"global_") + name;
                        if (currentInput_ != target) {
                            passes_.append(makeBlit(nodeId + JsText(u"_write_blit"), currentInput_, target, nodeId, temp, true));
                            ensureBlitProgram();
                            lastWrittenSurface_ = name;
                            JsObject twt;
                            twt.insert(JsText(u"kind"), t.value(JsText(u"kind")));
                            twt.insert(JsText(u"name"), name);
                            lastInlineWriteTarget_ = twt;
                        }
                    }
                    textureMap_.insert(nodeId + JsText(u"_out"), currentInput_);
                }
                continue;
            }
            if (builtin && op == JsText(u"_write3d")) {
                const JsValue tex3d = stepArgs.value(JsText(u"tex3d"));
                const JsValue geo = stepArgs.value(JsText(u"geo"));
                if (tex3d.isObject()) {
                    const JsText name = tex3d.toObject().value(JsText(u"name")).toString();
                    if (name != JsText(u"none") && !currentInput3d_.isEmpty()) {
                        const JsText targetVol = JsText(u"global_") + name;
                        exportedTextures_.insert(targetVol, currentInput3d_);
                        if (textureSpecs_.contains(currentInput3d_)) {
                            textureSpecs_.insert(targetVol, textureSpecs_.value(currentInput3d_));
                        }
                        if (pipelineUniforms_.contains(JsText(u"volumeSize"))) {
                            JsObject writer;
                            writer.insert(JsText(u"param"), currentVolumeSizeParam_);
                            writer.insert(JsText(u"value"), pipelineUniforms_.value(JsText(u"volumeSize")));
                            writtenVolumes_.insert(targetVol, writer);
                        }
                        if (currentInput3d_ != targetVol) {
                            passes_.append(makeBlit(nodeId + JsText(u"_write3d_vol_blit"), currentInput3d_, targetVol, nodeId, temp, true));
                            ensureBlitProgram();
                        }
                    }
                }
                if (geo.isObject()) {
                    const JsText name = geo.toObject().value(JsText(u"name")).toString();
                    if (name != JsText(u"none") && !currentInputGeo_.isEmpty()) {
                        const JsText targetGeo = JsText(u"global_") + name;
                        exportedTextures_.insert(targetGeo, currentInputGeo_);
                        if (textureSpecs_.contains(currentInputGeo_)) {
                            textureSpecs_.insert(targetGeo, textureSpecs_.value(currentInputGeo_));
                        }
                        if (currentInputGeo_ != targetGeo) {
                            passes_.append(makeBlit(nodeId + JsText(u"_write3d_geo_blit"), currentInputGeo_, targetGeo, nodeId, temp, true));
                            ensureBlitProgram();
                        }
                    }
                }
                textureMap_.insert(nodeId + JsText(u"_out"), currentInput_);
                textureMap_.insert(nodeId + JsText(u"_out3d"), currentInput3d_);
                textureMap_.insert(nodeId + JsText(u"_outGeo"), currentInputGeo_);
                continue;
            }
            if (builtin && (op == JsText(u"_subchain_begin") || op == JsText(u"_subchain_end"))) {
                registerPassthrough(nodeId);
                continue;
            }

            lastInlineWriteTarget_ = JsValue(JsValue::Null);

            if (stepArgs.value(JsText(u"_skip")).toBool(false)) {
                registerPassthrough(nodeId);
                continue;
            }

            const JsText effectName = op;
            const JsObject effectDef = registry_.getEffect(effectName);
            if (!registry_.hasEffect(effectName)) {
                JsObject err;
                err.insert(JsText(u"message"), JsText(u"Effect '%1' not found").arg(effectName));
                err.insert(JsText(u"step"), step);
                errors_.append(err);
                continue;
            }

            expandEffectStep(effectDef, step, stepArgs, effectName, nodeId, temp, stepPos, plan);
        }

        // final chain output (reference/03 §4.11)
        const JsValue writeVal = plan.value(JsText(u"write"));
        if (writeVal.isObject() && !currentInput_.isEmpty()) {
            const JsObject w = writeVal.toObject();
            const JsText outName = w.value(JsText(u"name")).toString();
            lastWrittenSurface_ = outName;
            bool alreadyWritten = false;
            if (lastInlineWriteTarget_.isObject()) {
                const JsObject t = lastInlineWriteTarget_.toObject();
                alreadyWritten = t.value(JsText(u"kind")).toString() == JsText(u"output")
                                  && t.value(JsText(u"name")).toString() == outName;
            }
            if (alreadyWritten) return;
            const JsText targetSurface = JsText(u"global_") + outName;
            if (currentInput_ != targetSurface) {
                passes_.append(makeBlit(JsText(u"final_blit_") + outName, currentInput_, targetSurface, JsText(), 0, false));
                ensureBlitProgram();
            }
        }
    }

    // reference/03 §4.4-§4.10 — one real effect step.
    void expandEffectStep(const JsObject& effectDef, const JsObject& step, const JsObject& stepArgs,
                           const JsText& effectName, const JsText& nodeId, int temp, int stepPos, const JsObject& plan) {
        JsObject scopedParamMap;  // original sizing param -> scoped name, in the order first scoped

        currentEffectDef_ = effectDef;
        currentStep_ = step;
        currentStepArgs_ = stepArgs;
        stepIdentity_ = stepElementIdentity(step, stepArgs);
        stepStateKey_ = elementStateKey(stepIdentity_, effectName);
        stepOwnState_ = JsObject();
        stepShared_ = JsObject();
        stepElementState_ = JsObject();
        stepStateId_ = !stepStateKey_.isEmpty() ? stepStateKey_ : nodeId;
        nodePrivateScopes_.clear();
        inlineBoundInputs_.clear();
        inlineBoundVolume_ = false;
        inlineBoundGeo_ = false;
        stepColorModeUniforms_ = JsObject();

        // Preserve legacy IDs for the first instance. Repeated private state
        // gets a node suffix; cooperating effects retain the shared chain
        // scope (reference expander.js's instanceScopeId / ownedTextures).
        if (!stepStateKey_.isEmpty()) {
            instanceScopeId_ = stepStateKey_;
        } else {
            instanceScopeId_ = seenEffects_.contains(effectName) ? chainScopeId_ + u'_' + nodeId : chainScopeId_;
        }
        seenEffects_.insert(effectName);
        ownedTextures_.clear();
        for (const JsText& name : effectDef.value(JsText(u"textures")).toObject().keys()) ownedTextures_.insert(name);
        for (const JsText& name : effectDef.value(JsText(u"textures3d")).toObject().keys()) ownedTextures_.insert(name);
        for (const JsValue& passValue : effectDef.value(JsText(u"passes")).toArray()) {
            const JsObject outputs = passValue.toObject().value(JsText(u"outputs")).toObject();
            for (auto it = outputs.constBegin(); it != outputs.constEnd(); ++it) {
                if (it.value().isString()) ownedTextures_.insert(it.value().toString());
            }
        }

        // Inline starter input binding: bind upstream surface/volume/geometry
        // to the starter's first unset input of matching kind in definition order.
        const bool isInlineStarter = !legacy1x_ && step.value(JsText(u"inlineStarter")).toBool(false);
        const JsValue stepFromVal = step.value(JsText(u"from"));
        if (isInlineStarter && !stepFromVal.isNull() && !stepFromVal.isUndefined()) {
            const JsText prevNodeId = nodeIdOf(stepFromVal.toInt());
            JsText upstream2d = textureMap_.value(prevNodeId + JsText(u"_out"));
            if (upstream2d.isEmpty()) upstream2d = currentInput_;
            JsText upstream3d = textureMap_.value(prevNodeId + JsText(u"_out3d"));
            if (upstream3d.isEmpty()) upstream3d = currentInput3d_;
            JsText upstreamGeo = textureMap_.value(prevNodeId + JsText(u"_outGeo"));
            if (upstreamGeo.isEmpty()) upstreamGeo = currentInputGeo_;
            JsSet<JsText> authoredSet;
            const JsValue authoredVal = step.value(JsText(u"authoredInputs"));
            if (authoredVal.isArray()) {
                for (const JsValue& av : authoredVal.toArray()) {
                    if (av.isString()) authoredSet.insert(av.toString());
                }
            }
            const JsObject globalsObj = effectDef.value(JsText(u"globals")).toObject();
            const JsList globalOrder = orderedGlobalKeys(registry_, effectName, globalsObj);
            bool bound2d = false;
            for (const JsText& gName : globalOrder) {
                if (authoredSet.contains(gName)) continue;
                const JsObject gDef = globalsObj.value(gName).toObject();
                const JsText gType = gDef.value(JsText(u"type")).toString();
                if (gType == JsText(u"surface") && !bound2d && !upstream2d.isEmpty()) {
                    inlineBoundInputs_.insert(gName, upstream2d);
                    bound2d = true;
                } else if (gType == JsText(u"volume") && !inlineBoundVolume_ && !upstream3d.isEmpty()) {
                    inlineBoundInputs_.insert(gName, upstream3d);
                    inlineBoundVolume_ = true;
                } else if (gType == JsText(u"geometry") && !inlineBoundGeo_ && !upstreamGeo.isEmpty()) {
                    inlineBoundInputs_.insert(gName, upstreamGeo);
                    inlineBoundGeo_ = true;
                }
            }
        }

        // 1. Particle-pipeline scope detection (§4.4 step 1).
        const JsObject textures = effectDef.value(JsText(u"textures")).toObject();
        currentCreatesParticleTextures_ = textures.contains(JsText(u"global_xyz"));
        if (currentCreatesParticleTextures_) {
            currentParticlePipelineId_ = stepStateId_;
            currentParticleOwner_ = {step.value(JsText(u"temp")), effectName, stepIdentity_,
                                     stepStateKey_.isEmpty() ? JsValue(JsValue::Null) : JsValue(stepStateKey_)};
            currentInputXyz_.clear();
            currentInputVel_.clear();
            currentInputRgba_.clear();
            currentParticleHeightTex_.clear();
            currentParticleDiffuseTex_.clear();
            currentParticleFieldActive_ = 0;
            currentParticleDiffuseActive_ = 0;
            pipelineUniforms_.remove(JsText(u"fieldActive"));
            pipelineUniforms_.remove(JsText(u"diffuseActive"));

            auto resolveEmitterSurface = [&](const JsText& paramName) -> JsText {
                if (inlineBoundInputs_.contains(paramName)) return inlineBoundInputs_.value(paramName);
                if (stepArgs.contains(paramName)) return resolveSurfaceArgValue(stepArgs.value(paramName));
                return JsText();
            };
            const JsText hTex = resolveEmitterSurface(JsText(u"heightTex"));
            if (!hTex.isEmpty()) {
                currentParticleHeightTex_ = hTex;
                currentParticleFieldActive_ = 1;
            }
            const JsText dTex = resolveEmitterSurface(JsText(u"diffuseTex"));
            if (!dTex.isEmpty()) {
                currentParticleDiffuseTex_ = dTex;
                currentParticleDiffuseActive_ = 1;
            }
        }
        const bool declaresVolumeSize = effectDef.value(JsText(u"globals")).toObject().contains(JsText(u"volumeSize"));
        inheritsUpstreamVolumeSize_ = declaresVolumeSize && !currentInput3d_.isEmpty()
            && !isInlineStarter && pipelineUniforms_.contains(JsText(u"volumeSize"));
        ownsVolumeSize_ = declaresVolumeSize && !inheritsUpstreamVolumeSize_;
        stepVolumeSizeParam_ = currentVolumeSizeParam_;
        if (ownsVolumeSize_) {
            if (!stepStateKey_.isEmpty()) {
                stepVolumeSizeParam_ = JsText(u"volumeSize_") + stepStateKey_;
            } else {
                stepVolumeSizeParam_ = claimSizeParam(volumeSizeParam_, true, nodeId);
            }
            currentVolumeSizeParam_ = stepVolumeSizeParam_;
        }
        inheritsUpstreamStateSize_ = !currentParticlePipelineId_.isEmpty()
            && !currentCreatesParticleTextures_ && pipelineUniforms_.contains(JsText(u"stateSize"));

        // 2. Compile-time defines (§4.5) — see file header for the
        // verified GLOBAL-name sort (not define-name).
        JsObject compileTimeDefines;
        JsText programDefineSuffix;
        collectDefines(effectDef, stepArgs, compileTimeDefines, programDefineSuffix);

        // The reference uses the step's override object in place of the
        // effect's shaders, including its program names and source fields.
        const JsText stepKey = JsText::fromLatin1(std::to_string(temp).c_str());
        const JsValue overrideValue = shaderOverrides_.value(stepKey);
        const bool hasOverride = overrideValue.isObject();
        JsObject shadersSource;
        if (hasOverride) {
            shadersSource = overrideValue.toObject();
        } else {
            const JsObject effectShaders = effectDef.value(JsText(u"shaders")).toObject();
            // The bundled edition supplies its shader table in manifest order.
            // The current catalog instead loads programs in pass order.
            if (legacyEdition_) {
                const JsText key = effectDef.value(JsText(u"namespace")).toString() + u'/' +
                                   effectDef.value(JsText(u"func")).toString();
                const auto table = legacyEdition_->shaderIndex.find(key);
                if (table != legacyEdition_->shaderIndex.end()) {
                    for (const auto& entry : table->second)
                        shadersSource.insert(entry.first, effectShaders.value(entry.first).toObject());
                }
            }
            for (const JsValue& passValue : effectDef.value(JsText(u"passes")).toArray()) {
                const JsText progName = passValue.toObject().value(JsText(u"program")).toString();
                if (!progName.isEmpty() && !shadersSource.contains(progName)) {
                    shadersSource.insert(progName, effectShaders.value(progName).toObject());
                }
            }
        }
        for (auto it = shadersSource.constBegin(); it != shadersSource.constEnd(); ++it) {
            const JsText progName = it.key();
            const JsText uniqueProgName = nodeId + u'_' + progName + programDefineSuffix;
            if (programs_.contains(uniqueProgName)) continue;
            JsObject entry = it.value().toObject();
            if (!hasOverride) {
                const bool hasInlineWgsl = entry.value(JsText(u"wgsl")).isString()
                    && !entry.value(JsText(u"wgsl")).toString().isEmpty();
                const JsText ns = effectDef.value(JsText(u"namespace")).toString();
                const JsText func = effectDef.value(JsText(u"func")).toString();
                const bool isUserEffect = (ns == JsText(u"user"))
                    || effectName.startsWith(JsText(u"user."))
                    || effectName.startsWith(JsText(u"user/"));
                if (legacyEdition_ && !isUserEffect && !hasInlineWgsl) {
                    const JsText effectId = ns + u'/' + func;
                    const std::optional<JsText> legacyWgsl = lookupLegacy1xShader(*legacyEdition_, effectId, progName);
                    if (legacyWgsl) {
                        entry.insert(JsText(u"wgsl"), *legacyWgsl);
                    } else {
                        JsObject err;
                        err.insert(JsText(u"code"), JsText(u"ERR_MISSING_LEGACY_SHADER"));
                        err.insert(JsText(u"message"),
                                   JsText(u"ERR_MISSING_LEGACY_SHADER: ") + effectId + u'/' + progName
                                       + u" missing in legacy 1.x edition " + legacyEdition_->edition);
                        err.insert(JsText(u"step"), step);
                        errors_.append(err);
                    }
                } else if (!hasInlineWgsl) {
                    const JsText shaderPath = JsText(u"wgsl/") + ns + u'/' + func + u'/' + progName + JsText(u".wgsl");
                    if (const CatalogFile* shader = catalog_find(shaderPath.toStdString())) {
                        entry.insert(JsText(u"wgsl"), JsText::fromUtf8(std::string(shader->bytes)));
                    }
                }
            }
            JsValue layout = effectDef.value(JsText(u"uniformLayouts")).toObject().value(progName);
            if (layout.isUndefined() || layout.isNull()) layout = effectDef.value(JsText(u"uniformLayout"));
            if (!layout.isUndefined()) entry.insert(JsText(u"uniformLayout"), layout);
            entry.insert(JsText(u"defines"), compileTimeDefines);
            programs_.insert(uniqueProgName, entry);
        }

        // 4. Texture-spec collection, 2D then 3D (§6).
        collectTextures2d(effectDef, nodeId, scopedParamMap);
        collectTextures3d(effectDef, nodeId);

        // 5. Resolve input cursor from step.from.
        const JsValue fromVal = step.value(JsText(u"from"));
        if (!fromVal.isNull() && !fromVal.isUndefined()) {
            currentInput_ = textureMap_.value(nodeIdOf(fromVal.toInt()) + JsText(u"_out"));
        }

        // 6. Globals -> pipelineUniforms defaults + colorMode (§4.7).
        applyGlobalDefaults(effectDef, stepArgs, effectName);

        // 7/8. Args two passes (§4.8).
        JsSet<JsText> colorModeControlled;
        argsFirstPass(effectDef, stepArgs, colorModeControlled);
        argsSecondPass(effectDef, stepArgs, colorModeControlled);

        // 9. Per-pass expansion (§4.9).
        expandPasses(effectDef, step, stepArgs, effectName, nodeId, temp, stepPos, plan,
                     compileTimeDefines, programDefineSuffix, scopedParamMap);

        // 10. Cursor updates (§4.10).
        if (step.value(JsText(u"inlineStarter")).toBool(false)) clearReplacedChannels(effectDef, nodeId);
        updateCursorsAfterPasses(effectDef, nodeId, step.value(JsText(u"from")));

        JsObject record;
        record.insert(JsText(u"op"), effectName);
        record.insert(JsText(u"state"), stepOwnState_);
        if (!stepShared_.isEmpty()) record.insert(JsText(u"shared"), stepShared_);
        stepStateKeys_.insert(stepKey, record);
        if (!stepStateKey_.isEmpty()) {
            JsObject element;
            element.insert(JsText(u"op"), effectName);
            element.insert(JsText(u"key"), stepStateKey_);
            element.insert(JsText(u"state"), stepElementState_);
            elementKeys_.insert(stepIdentity_.toString(), element);
        }
    }

    // An inline starter that replaces the chain image without consuming or
    // producing a 3D, geometry or particle channel clears the upstream one.
    void clearReplacedChannels(const JsObject& effectDef, const JsText& nodeId) {
        auto declares = [&](const char16_t* field) {
            const JsValue value = effectDef.value(JsText(field));
            return value.isString() && !value.toString().isEmpty();
        };
        if (!inlineBoundVolume_ && !declares(u"outputTex3d")
            && textureMap_.value(nodeId + JsText(u"_out3d")).isEmpty()) {
            currentInput3d_.clear();
        }
        if (!inlineBoundGeo_ && !declares(u"outputGeo")) currentInputGeo_.clear();
        if (!currentCreatesParticleTextures_ && !declares(u"outputXyz")
            && textureMap_.value(nodeId + JsText(u"_outXyz")).isEmpty()
            && !findCooperatingGroupResource(effectDef, JsText(u"global_xyz"))) {
            currentInputXyz_.clear();
            currentInputVel_.clear();
            currentInputRgba_.clear();
            currentParticlePipelineId_.clear();
            currentParticleOwner_ = {};
        }
    }

    // reference/03 §4.5. Sorted by GLOBAL name (verified against the live
    // JS source — see file header "PARITY-CRITICAL DEVIATION").
    void collectDefines(const JsObject& effectDef, const JsObject& stepArgs,
                         JsObject& outDefines, JsText& outSuffix) {
        const JsObject globals = effectDef.value(JsText(u"globals")).toObject();
        if (globals.isEmpty()) return;
        JsList sortedGlobalNames = globals.keys();
        std::sort(sortedGlobalNames.begin(), sortedGlobalNames.end());

        JsVector<std::pair<JsText, JsValue>> entries; // (defineName, value), in insertion order
        for (const JsText& globalName : sortedGlobalNames) {
            const JsObject def = globals.value(globalName).toObject();
            const JsValue defineNameVal = def.value(JsText(u"define"));
            if (!defineNameVal.isString()) continue;
            const JsText defineName = defineNameVal.toString();

            JsValue value = def.value(JsText(u"default"));
            if (stepArgs.contains(globalName)) {
                value = resolveArgValue(stepArgs.value(globalName));
            }
            value = resolveMemberIfNeeded(std_(), def, value);
            if (!isMissing(value)) {
                entries.append({defineName, value});
            }
        }
        for (const auto& e : entries) {
            outDefines.insert(e.first, e.second);
            outSuffix += JsText(u"__") + e.first + u'_' + jsStringOf(e.second);
        }
    }

    const JsObject& std_() const { return registry_.enums().std(); }

    void collectTextures2d(const JsObject& effectDef, const JsText& nodeId, JsObject& scopedParamMap) {
        const JsObject textures = effectDef.value(JsText(u"textures")).toObject();
        for (auto it = textures.constBegin(); it != textures.constEnd(); ++it) {
            const JsText texName = it.key();
            const JsObject spec = it.value().toObject();
            const bool isGlobal = texName.startsWith(JsText(u"global_"));
            bool isSharedParticle = legacy1x_ && isParticleTexture(texName);
            if (!legacy1x_ && isGlobal) {
                const auto resource = findCooperatingGroupResource(effectDef, texName);
                isSharedParticle = resource && resource->group == JsText(u"particles");
            }
            const bool shouldScopeAsParticle = isSharedParticle && !currentParticlePipelineId_.isEmpty();

            const JsText virtualTexId = isGlobal ? scopeChainTex(texName, nodeId) : (stepStateId_ + u'_' + texName);
            if (!isGlobal) {
                recordState(texName, virtualTexId, true);
            } else if (legacy1x_) {
                recordState(texName, virtualTexId,
                            shouldScopeAsParticle ? currentCreatesParticleTextures_ : isPrivateGlobal(texName));
            }

            const bool isPrivateTex = !isGlobal || isPrivateGlobal(texName);
            // Scope a dimension's param to this pipeline, element or chain, and
            // keep the mapping so its uniform value reaches the scoped name.
            auto scopedName = [&](const JsText& original) -> JsText {
                if (shouldScopeAsParticle) return original + u'_' + currentParticlePipelineId_;
                if (!stepStateKey_.isEmpty() && isPrivateTex) return original + u'_' + stepStateKey_;
                return claimSizeParam(original + u'_' + chainScopeId_, isPrivateTex, nodeId);
            };
            auto scopeDimension = [&](const JsValue& dimension) -> JsValue {
                if (!dimension.isObject()) return dimension;
                JsObject scopedDimension = dimension.toObject();
                for (const char16_t* field : {u"param", u"screenDivide"}) {
                    const JsText member(field);
                    if (!scopedDimension.contains(member)) continue;
                    const JsText original = scopedDimension.value(member).toString();
                    const bool isParam = member == JsText(u"param");
                    const bool isVolumeSize = isParam && original == JsText(u"volumeSize");
                    // A downstream particle effect reads the emitter's size
                    // and never writes its own default over it.
                    const bool inheritsEmitterSize = isParam && original == JsText(u"stateSize")
                        && !currentParticlePipelineId_.isEmpty() && !currentCreatesParticleTextures_;
                    const JsText scoped = isVolumeSize ? stepVolumeSizeParam_
                        : inheritsEmitterSize ? JsText(original + u'_' + currentParticlePipelineId_) : scopedName(original);
                    recordState(original, scoped, isVolumeSize ? ownsVolumeSize_
                        : shouldScopeAsParticle || inheritsEmitterSize ? currentCreatesParticleTextures_ : isPrivateTex);
                    if (!inheritsEmitterSize) scopedParamMap.insert(original, scoped);
                    scopedDimension.insert(member, scoped);
                    break;
                }
                return scopedDimension;
            };
            JsObject resolvedSpec = spec;
            resolvedSpec.insert(JsText(u"width"), scopeDimension(spec.value(JsText(u"width"))));
            resolvedSpec.insert(JsText(u"height"), scopeDimension(spec.value(JsText(u"height"))));
            textureSpecs_.insert(virtualTexId, resolvedSpec);
        }
    }

    void collectTextures3d(const JsObject& effectDef, const JsText& nodeId) {
        const JsObject textures3d = effectDef.value(JsText(u"textures3d")).toObject();
        for (auto it = textures3d.constBegin(); it != textures3d.constEnd(); ++it) {
            const JsText texName = it.key();
            const bool isGlobal = texName.startsWith(JsText(u"global_"));
            const JsText virtualTexId = isGlobal ? scopeChainTex(texName, nodeId) : (stepStateId_ + u'_' + texName);
            if (!isGlobal || legacy1x_) recordState(texName, virtualTexId, !isGlobal || isPrivateGlobal(texName));
            JsObject spec = it.value().toObject();
            spec.insert(JsText(u"is3D"), true);
            textureSpecs_.insert(virtualTexId, spec);
        }
    }

    // reference/03 §4.7.
    void applyGlobalDefaults(const JsObject& effectDef, const JsObject& stepArgs, const JsText& effectKey) {
        const JsObject globals = effectDef.value(JsText(u"globals")).toObject();
        const JsList order = orderedGlobalKeys(registry_, effectKey, globals);
        for (const JsText& globalName : order) {
            const JsObject def = globals.value(globalName).toObject();
            const JsValue uniformVal = def.value(JsText(u"uniform"));
            const JsValue defaultVal = def.value(JsText(u"default"));
            if (uniformVal.isString() && !isMissing(defaultVal)) {
                const JsText uniformName = uniformVal.toString();
                const bool resetOwnVolume = uniformName == JsText(u"volumeSize") && ownsVolumeSize_;
                const bool resetOwnState = uniformName == JsText(u"stateSize") && currentCreatesParticleTextures_;
                if (resetOwnVolume || resetOwnState || !pipelineUniforms_.contains(uniformName)) {
                    JsValue val = resolveMemberIfNeeded(std_(), def, defaultVal);
                    pipelineUniforms_.insert(uniformName, val);
                }
            }
            if (def.value(JsText(u"type")).toString() == JsText(u"surface")) {
                const JsValue cmu = def.value(JsText(u"colorModeUniform"));
                if (cmu.isString()) {
                    const JsText cmuName = cmu.toString();
                    if (inlineBoundInputs_.contains(globalName)) {
                        stepColorModeUniforms_.insert(cmuName, 1);
                        if (!isParticleForwardedFlag(globalName, cmuName)) {
                            pipelineUniforms_.insert(cmuName, 1);
                        }
                    } else if (shouldInheritParticleSurface(globalName)) {
                        if (globalName == JsText(u"heightTex") && cmuName == JsText(u"fieldActive")) {
                            stepColorModeUniforms_.insert(JsText(u"fieldActive"), currentParticleFieldActive_);
                        } else if (globalName == JsText(u"diffuseTex") && cmuName == JsText(u"diffuseActive")) {
                            stepColorModeUniforms_.insert(JsText(u"diffuseActive"), currentParticleDiffuseActive_);
                        }
                    } else if (!stepArgs.contains(globalName)) {
                        const bool isNone = defaultVal.isString() && defaultVal.toString() == JsText(u"none");
                        const int activeVal = isNone ? 0 : 1;
                        stepColorModeUniforms_.insert(cmuName, activeVal);
                        if (!isParticleForwardedFlag(globalName, cmuName)) {
                            pipelineUniforms_.insert(cmuName, activeVal);
                        }
                    }
                }
            }
        }
    }

    // reference/03 §4.8 first pass.
    void argsFirstPass(const JsObject& effectDef, const JsObject& stepArgs, JsSet<JsText>& colorModeControlled) {
        const JsObject globals = effectDef.value(JsText(u"globals")).toObject();
        for (auto it = inlineBoundInputs_.constBegin(); it != inlineBoundInputs_.constEnd(); ++it) {
            const JsValue cmu = globals.value(it.key()).toObject().value(JsText(u"colorModeUniform"));
            if (cmu.isString()) colorModeControlled.insert(cmu.toString());
        }
        for (auto it = stepArgs.constBegin(); it != stepArgs.constEnd(); ++it) {
            if (inlineBoundInputs_.contains(it.key())) continue;
            if (shouldInheritParticleSurface(it.key())) {
                const JsValue cmu = globals.value(it.key()).toObject().value(JsText(u"colorModeUniform"));
                if (cmu.isString()) colorModeControlled.insert(cmu.toString());
                continue;
            }
            const JsValue arg = it.value();
            const JsObject globalDef = globals.value(it.key()).toObject();
            if (!isTextureArg(arg)
                && !(arg.isString() && globalDef.value(JsText(u"type")).toString() == JsText(u"surface"))) {
                continue;
            }
            const JsValue cmu = globalDef.value(JsText(u"colorModeUniform"));
            if (cmu.isString()) {
                const JsText cmuName = cmu.toString();
                const bool isNone = (arg.isString() ? arg : arg.toObject().value(JsText(u"name"))) == JsText(u"none");
                const int activeVal = isNone ? 0 : 1;
                stepColorModeUniforms_.insert(cmuName, activeVal);
                if (!isParticleForwardedFlag(it.key(), cmuName)) {
                    pipelineUniforms_.insert(cmuName, activeVal);
                }
                colorModeControlled.insert(cmuName);
            }
        }
    }

    // reference/03 §4.8 second pass.
    void argsSecondPass(const JsObject& effectDef, const JsObject& stepArgs, const JsSet<JsText>& colorModeControlled) {
        const JsObject globals = effectDef.value(JsText(u"globals")).toObject();
        for (auto it = stepArgs.constBegin(); it != stepArgs.constEnd(); ++it) {
            const JsText argName = it.key();
            const JsValue arg = it.value();
            if (isTextureArg(arg) || argName == JsText(u"_id") || argName == JsText(u"_seed") || argName == JsText(u"_drawOp")) continue;

            JsText uniformName = argName;
            const JsObject globalDef = globals.value(argName).toObject();
            const JsValue uniformOverride = globalDef.value(JsText(u"uniform"));
            if (uniformOverride.isString()) uniformName = uniformOverride.toString();

            if (colorModeControlled.contains(uniformName)) continue;
            if (uniformName == JsText(u"volumeSize") && inheritsUpstreamVolumeSize_) continue;
            if (uniformName == JsText(u"stateSize") && inheritsUpstreamStateSize_) {
                continue;
            }
            pipelineUniforms_.insert(uniformName, resolveArgValue(arg));
        }
    }

    void updateCursorsAfterPasses(const JsObject& effectDef, const JsText& nodeId, const JsValue& stepFrom) {
        currentInput_ = textureMap_.value(nodeId + JsText(u"_out"));

        const JsValue outputTexVal = effectDef.value(JsText(u"outputTex"));
        if (outputTexVal.isString() && currentInput_.isEmpty()) {
            const JsText internalTexName = outputTexVal.toString();
            if (internalTexName == JsText(u"inputTex")) {
                // reference/03 §4.10: restore from the previous node's
                // output when this effect's outputTex declaration is
                // itself just "inputTex" (a 2D passthrough effect).
                if (!stepFrom.isNull() && !stepFrom.isUndefined()) {
                    const JsText prevOutKey = nodeIdOf(stepFrom.toInt()) + JsText(u"_out");
                    const JsText prevOutput = textureMap_.value(prevOutKey);
                    if (!prevOutput.isEmpty()) {
                        textureMap_.insert(nodeId + JsText(u"_out"), prevOutput);
                        currentInput_ = prevOutput;
                    }
                }
            } else {
                const JsText virtualTexId = internalTexName.startsWith(JsText(u"global_"))
                                                  ? scopeChainTex(internalTexName, nodeId)
                                                  : (stepStateId_ + u'_' + internalTexName);
                textureMap_.insert(nodeId + JsText(u"_out"), virtualTexId);
                currentInput_ = virtualTexId;
            }
        }

        const JsText out3d = textureMap_.value(nodeId + JsText(u"_out3d"));
        if (!out3d.isEmpty()) currentInput3d_ = out3d;
        const JsText outXyz = textureMap_.value(nodeId + JsText(u"_outXyz"));
        if (!outXyz.isEmpty()) currentInputXyz_ = outXyz;
        const JsText outVel = textureMap_.value(nodeId + JsText(u"_outVel"));
        if (!outVel.isEmpty()) currentInputVel_ = outVel;
        const JsText outRgba = textureMap_.value(nodeId + JsText(u"_outRgba"));
        if (!outRgba.isEmpty()) currentInputRgba_ = outRgba;

        const JsValue outputTex3dVal = effectDef.value(JsText(u"outputTex3d"));
        if (outputTex3dVal.isString() && out3d.isEmpty()) {
            const JsText internalTexName = outputTex3dVal.toString();
            if (internalTexName == JsText(u"inputTex3d")) {
                if (!currentInput3d_.isEmpty()) textureMap_.insert(nodeId + JsText(u"_out3d"), currentInput3d_);
            } else {
                const JsText virtualTexId = internalTexName.startsWith(JsText(u"global_"))
                                                  ? scopeChainTex(internalTexName, nodeId)
                                                  : (stepStateId_ + u'_' + internalTexName);
                textureMap_.insert(nodeId + JsText(u"_out3d"), virtualTexId);
                currentInput3d_ = virtualTexId;
            }
        }

        const JsValue outputGeoVal = effectDef.value(JsText(u"outputGeo"));
        if (outputGeoVal.isString()) {
            const JsText geoTexName = outputGeoVal.toString();
            if (geoTexName == JsText(u"inputGeo")) {
                if (!currentInputGeo_.isEmpty()) textureMap_.insert(nodeId + JsText(u"_outGeo"), currentInputGeo_);
            } else {
                const JsText virtualGeoId = stepStateId_ + u'_' + geoTexName;
                textureMap_.insert(nodeId + JsText(u"_outGeo"), virtualGeoId);
                currentInputGeo_ = virtualGeoId;
            }
        }

        applyAgentPassthrough(effectDef, JsText(u"outputXyz"), nodeId, JsText(u"_outXyz"), JsText(u"inputXyz"),
                               outXyz, currentInputXyz_);
        applyAgentPassthrough(effectDef, JsText(u"outputVel"), nodeId, JsText(u"_outVel"), JsText(u"inputVel"),
                               outVel, currentInputVel_);
        applyAgentPassthrough(effectDef, JsText(u"outputRgba"), nodeId, JsText(u"_outRgba"), JsText(u"inputRgba"),
                               outRgba, currentInputRgba_);
    }

    void applyAgentPassthrough(const JsObject& effectDef, const JsText& declKey, const JsText& nodeId,
                                const JsText& outSuffix, const JsText& reuseKeyword, const JsText& already,
                                JsText& cursor) {
        if (!already.isEmpty()) return; // out* already set this step (§4.10 `!outXyz` guard)
        const JsValue declVal = effectDef.value(declKey);
        if (!declVal.isString()) return;
        const JsText texName = declVal.toString();
        if (texName == reuseKeyword) {
            if (!cursor.isEmpty()) textureMap_.insert(nodeId + outSuffix, cursor);
        } else {
            const JsText virtualId = texName.startsWith(JsText(u"global_")) ? scopeChainTex(texName, nodeId)
                                                                                     : (stepStateId_ + u'_' + texName);
            textureMap_.insert(nodeId + outSuffix, virtualId);
            cursor = virtualId;
        }
    }

    // reference/03 §4.9 — builds each Pass for this effect step.
    void expandPasses(const JsObject& effectDef, const JsObject& step, const JsObject& stepArgs,
                       const JsText& effectName, const JsText& nodeId, int temp, int stepPos, const JsObject& plan,
                       const JsObject& compileTimeDefines, const JsText& programDefineSuffix,
                       const JsObject& scopedParamMap) {
        const JsArray effectPasses = effectDef.value(JsText(u"passes")).toArray();
        const JsObject globals = effectDef.value(JsText(u"globals")).toObject();
        const JsList orderedGlobals = orderedGlobalKeys(registry_, effectName, globals);

        JsVector<PassKeyOrder> keyOrders;
        for (const JsValue& item : effectPasses) {
            const JsObject passDef = item.toObject();
            keyOrders.append({passDef.value(u"inputs").toObject().keys(),
                              passDef.value(u"outputs").toObject().keys()});
        }

        // Uniform names gated by ANY pass's conditions.runIf/skipIf (reference expander.js
        // `conditionalUniforms`). A choice-bearing global normally has NO uniformSpecs entry
        // (percentage-based automation scaling doesn't apply to a discrete selector) — but a
        // conditional selector like viewMode/blendMode/shapeMode must resolve to the SAME
        // integer in every shader pass and in CPU-side pass selection, so it gets one anyway.
        JsSet<JsText> conditionalUniforms;
        for (const JsValue& pv : effectPasses) {
            const JsObject cond = pv.toObject().value(JsText(u"conditions")).toObject();
            for (const JsValue& c : cond.value(JsText(u"runIf")).toArray()) {
                conditionalUniforms.insert(c.toObject().value(JsText(u"uniform")).toString());
            }
            for (const JsValue& c : cond.value(JsText(u"skipIf")).toArray()) {
                conditionalUniforms.insert(c.toObject().value(JsText(u"uniform")).toString());
            }
        }

        for (int i = 0; i < std::ssize(effectPasses); ++i) {
            const JsObject passDef = effectPasses.at(i).toObject();

            ExpandedPass pass;
            pass.id = JsText(u"%1_pass_%2").arg(nodeId).arg(i);
            pass.program = JsText(u"%1_%2%3").arg(nodeId, passDef.value(JsText(u"program")).toString(), programDefineSuffix);
            pass.entryPoint = passDef.value(JsText(u"entryPoint"));
            pass.drawMode = passDef.value(JsText(u"drawMode"));
            pass.drawBuffers = passDef.value(JsText(u"drawBuffers"));
            pass.count = passDef.value(JsText(u"count"));
            pass.countUniform = passDef.value(JsText(u"countUniform"));
            pass.repeat = passDef.value(JsText(u"repeat"));
            pass.blend = passDef.value(JsText(u"blend"));
            pass.conditions = passDef.value(JsText(u"conditions"));
            pass.workgroups = passDef.value(JsText(u"workgroups"));
            pass.storageBuffers = passDef.value(JsText(u"storageBuffers"));
            // Pass-field propagation (reference fa83eeabf): copied verbatim.
            pass.passName = passDef.value(JsText(u"name"));
            pass.passType = passDef.value(JsText(u"type"));
            pass.clear = passDef.value(JsText(u"clear"));
            pass.viewport = passDef.value(JsText(u"viewport"));
            pass.samplerTypes = passDef.value(JsText(u"samplerTypes"));

            // Pass-level compile-time defines (reference/03-era `.flatMap()` per-variant pass
            // cloning: several clones of the same `program` name, each carrying its own
            // `defines`, e.g. pointsBillboardRender's deposit_0/deposit_1/depositDefocus_1/...).
            // Mirrors reference expander.js: append a sorted-key suffix to the program cache id
            // and, on first use, clone the base (node-level) program entry with defines =
            // {...compileTimeDefines, ...passDef.defines}. `pass.passDefines` ALSO carries the
            // resolved value directly (consumed by normalizePass()/toRawPassJson()) rather than
            // requiring every caller to re-derive it from `programs_[pass.program]`.
            if (!compileTimeDefines.isEmpty()) pass.passDefines = compileTimeDefines;
            const JsValue passDefinesVal = passDef.value(JsText(u"defines"));
            if (passDefinesVal.isObject() && !passDefinesVal.toObject().isEmpty()) {
                const JsObject passDefines = passDefinesVal.toObject();
                const JsValue baseProgramVal = programs_.value(pass.program);
                JsList defineKeys = passDefines.keys();
                std::sort(defineKeys.begin(), defineKeys.end());
                JsText passDefineSuffix;
                for (const JsText& k : defineKeys) {
                    passDefineSuffix += JsText(u"__") + k + u'_' + jsStringOf(passDefines.value(k));
                }
                pass.program += passDefineSuffix;
                JsObject mergedDefines = compileTimeDefines;
                for (auto dit = passDefines.constBegin(); dit != passDefines.constEnd(); ++dit) {
                    mergedDefines.insert(dit.key(), dit.value());
                }
                pass.passDefines = mergedDefines;
                if (baseProgramVal.isObject() && !programs_.contains(pass.program)) {
                    JsObject clonedEntry = baseProgramVal.toObject();
                    clonedEntry.insert(JsText(u"defines"), mergedDefines);
                    programs_.insert(pass.program, clonedEntry);
                }
            }

            pass.effectKey = effectName;
            const JsValue funcVal = effectDef.value(JsText(u"func"));
            pass.effectFunc = funcVal.isString() && !funcVal.toString().isEmpty() ? funcVal : JsValue(effectName);
            const JsValue nsVal = effectDef.value(JsText(u"namespace"));
            const JsValue sourceNsVal = effectDef.contains(JsText(u"sourceNamespace"))
                ? effectDef.value(JsText(u"sourceNamespace")) : nsVal;
            pass.effectNamespace = (sourceNsVal.isString() && !sourceNsVal.toString().isEmpty())
                ? sourceNsVal : JsValue(JsValue::Null);
            pass.nodeId = nodeId;
            pass.stateId = stepStateKey_;
            pass.stepIndex = temp;
            pass.inheritsVolumeSize = inheritsUpstreamVolumeSize_;
            pass.inheritsStateSize = inheritsUpstreamStateSize_;

            pass.uniforms = pipelineUniforms_;
            for (auto scIt = stepColorModeUniforms_.constBegin(); scIt != stepColorModeUniforms_.constEnd(); ++scIt) {
                pass.uniforms.insert(scIt.key(), scIt.value());
            }

            // step 5: defaults fill
            for (const JsText& gk : orderedGlobals) {
                const JsObject def = globals.value(gk).toObject();
                const JsValue uniformVal = def.value(JsText(u"uniform"));
                const JsValue defaultVal = def.value(JsText(u"default"));
                if (!uniformVal.isString() || isMissing(defaultVal)) continue;
                const JsText uName = uniformVal.toString();
                if (pass.uniforms.contains(uName)) continue;
                JsValue val = resolveMemberIfNeeded(std_(), def, defaultVal);
                pass.uniforms.insert(uName, val);
                pipelineUniforms_.insert(uName, val);
            }

            // step 6: uniformSpecs
            pass.hasUniformSpecs = true;
            for (const JsText& gk : orderedGlobals) {
                const JsObject def = globals.value(gk).toObject();
                const JsValue uniformVal = def.value(JsText(u"uniform"));
                const JsText uName = uniformVal.isString() ? uniformVal.toString() : gk;
                const JsText type = def.value(JsText(u"type")).toString();
                const bool hasChoices = def.value(JsText(u"choices")).isObject();
                if ((type == JsText(u"float") || type == JsText(u"int")) && !hasChoices) {
                    JsObject range;
                    range.insert(JsText(u"type"), type);
                    const JsValue minVal = def.value(JsText(u"min"));
                    const JsValue maxVal = def.value(JsText(u"max"));
                    range.insert(JsText(u"min"), minVal.isDouble() ? minVal : JsValue(0));
                    range.insert(JsText(u"max"), maxVal.isDouble() ? maxVal : JsValue(100));
                    pass.uniformSpecs.insert(uName, range);
                } else if (type == JsText(u"int") && hasChoices) {
                    // Under a 1.x edition only the selectors that pass
                    // conditions read carry a spec.
                    if (legacy1x_ && !conditionalUniforms.contains(uName)) continue;
                    JsObject spec;
                    spec.insert(JsText(u"type"), JsText(u"int"));
                    if (conditionalUniforms.contains(uName)) {
                        spec.insert(JsText(u"legacyRound"), true);
                    }
                    const JsValue minVal = def.value(JsText(u"min"));
                    const JsValue maxVal = def.value(JsText(u"max"));
                    if (minVal.isDouble() && maxVal.isDouble()) {
                        spec.insert(JsText(u"min"), minVal);
                        spec.insert(JsText(u"max"), maxVal);
                    }
                    pass.uniformSpecs.insert(uName, spec);
                } else if (type == JsText(u"vec3")) {
                    const JsArray min = vec3Bound(def.value(JsText(u"min")));
                    const JsArray max = vec3Bound(def.value(JsText(u"max")));
                    if (min.isEmpty() || max.isEmpty()) continue;
                    JsObject range;
                    range.insert(JsText(u"type"), type);
                    range.insert(JsText(u"min"), min);
                    range.insert(JsText(u"max"), max);
                    pass.uniformSpecs.insert(uName, range);
                }
            }

            // step 7: args -> uniforms
            for (auto it = stepArgs.constBegin(); it != stepArgs.constEnd(); ++it) {
                const JsText argName = it.key();
                const JsValue arg = it.value();
                if (isTextureArg(arg) || argName == JsText(u"_id") || argName == JsText(u"_seed") || argName == JsText(u"_drawOp")) continue;

                JsText uniformName = argName;
                const JsObject globalDef = globals.value(argName).toObject();
                const JsValue uniformOverride = globalDef.value(JsText(u"uniform"));
                if (uniformOverride.isString()) uniformName = uniformOverride.toString();

                bool isControlled = false;
                for (auto git = globals.constBegin(); git != globals.constEnd(); ++git) {
                    if (git.value().toObject().value(JsText(u"colorModeUniform")).toString() == uniformName
                        && git.value().toObject().contains(JsText(u"colorModeUniform"))) {
                        isControlled = true;
                        break;
                    }
                }
                if (isControlled) continue;
                if (uniformName == JsText(u"volumeSize") && inheritsUpstreamVolumeSize_) {
                    continue;
                }
                if (uniformName == JsText(u"stateSize") && inheritsUpstreamStateSize_) {
                    continue;
                }
                const JsValue resolved = resolveArgValue(arg);
                pass.uniforms.insert(uniformName, resolved);
                pipelineUniforms_.insert(uniformName, resolved);
            }

            // step 8: pass-level uniform wiring
            const JsObject passDefUniforms = passDef.value(JsText(u"uniforms")).toObject();
            for (auto it = passDefUniforms.constBegin(); it != passDefUniforms.constEnd(); ++it) {
                const JsText uniformName = it.key();
                // A literal number specializes draws that share a program (e.g. depthMerge's
                // per-clone `runLength`), without exposing internal pass selection as a DSL
                // arg — reference expander.js: `if (typeof globalRef === 'number') { ...; continue }`.
                if (it.value().isDouble()) {
                    pass.uniforms.insert(uniformName, it.value());
                    continue;
                }
                const JsText globalRef = it.value().toString();
                // Record a renamed mapping so runtime parameter updates reach
                // this shader uniform too (reference bd773801, expander.js:
                // `if (globalRef !== uniformName) { ... pass.uniformAliases }`,
                // consumed by runtime/uniform-aliases.js).
                if (!globalRef.isEmpty() && globalRef != uniformName) {
                    pass.uniformAliases.insert(uniformName, globalRef);
                    if (globals.contains(globalRef)) {
                        const JsObject gdef = globals.value(globalRef).toObject();
                        // A renamed vec3 uniform keeps its parameter's component ranges.
                        const JsText gType = gdef.value(JsText(u"type")).toString();
                        if (gType == JsText(u"vec3")
                            || (gType == JsText(u"int") && !pass.uniformSpecs.contains(uniformName))) {
                            const JsText gUniform = gdef.value(JsText(u"uniform")).isString()
                                ? gdef.value(JsText(u"uniform")).toString() : globalRef;
                            if (pass.uniformSpecs.contains(gUniform)) {
                                pass.uniformSpecs.insert(uniformName, pass.uniformSpecs.value(gUniform));
                            }
                        }
                    }
                }
                if (pipelineUniforms_.contains(uniformName)) {
                    pass.uniforms.insert(uniformName, pipelineUniforms_.value(uniformName));
                } else if (!globalRef.isEmpty() && pipelineUniforms_.contains(globalRef)) {
                    pass.uniforms.insert(uniformName, pipelineUniforms_.value(globalRef));
                } else if (!globalRef.isEmpty() && globals.contains(globalRef)) {
                    const JsObject gdef = globals.value(globalRef).toObject();
                    const JsValue gdefault = gdef.value(JsText(u"default"));
                    if (!isMissing(gdefault)) {
                        pass.uniforms.insert(uniformName, resolveMemberIfNeeded(std_(), gdef, gdefault));
                    }
                }
            }

            // step 9: palette expansion
            expandPalettes(globals, orderedGlobals, pass);

            // steps 10/11: inputs / outputs
            mapInputs(effectDef, passDef, step, stepArgs, nodeId, plan, i, keyOrders, pass);
            mapStorageTextures(passDef, nodeId, plan, i, effectPasses.size(), stepPos, pass);
            mapOutputs(passDef, nodeId, plan, i, effectPasses.size(), stepPos, keyOrders, pass);

            // step 12: scoped-param propagation
            for (auto spIt = scopedParamMap.constBegin(); spIt != scopedParamMap.constEnd(); ++spIt) {
                const JsText orig = spIt.key();
                const JsText scoped = spIt.value().toString();
                if (pass.uniforms.contains(orig)) {
                    pass.uniforms.insert(scoped, pass.uniforms.value(orig));
                    pipelineUniforms_.insert(scoped, pass.uniforms.value(orig));
                }
            }
            pass.scopedParams = scopedParamMap;
            for (const JsText& bound : orderedGlobals) {
                if (inlineBoundInputs_.contains(bound)) pass.inlineInputs.insert(bound, inlineBoundInputs_.value(bound));
            }

            passes_.append(pass);
        }
    }

    void expandPalettes(const JsObject& globals, const JsList& orderedGlobals, ExpandedPass& pass) {
        for (const JsText& gk : orderedGlobals) {
            const JsObject def = globals.value(gk).toObject();
            if (def.value(JsText(u"type")).toString() != JsText(u"palette")) continue;
            const JsValue uniformVal = def.value(JsText(u"uniform"));
            const JsText uName = uniformVal.isString() ? uniformVal.toString() : gk;
            const JsValue indexVal = pass.uniforms.value(uName);
            if (!indexVal.isDouble()) continue;
            const double index = indexVal.toDouble();
            if (!(index > 0.0 && index <= 55.0) || std::trunc(index) != index) continue;
            const JsObject expanded = expandPaletteVectors(static_cast<int>(index));
            if (expanded.isEmpty()) continue;
            for (auto it = expanded.constBegin(); it != expanded.constEnd(); ++it) {
                if (pass.uniforms.contains(it.key())) {
                    pass.uniforms.insert(it.key(), it.value());
                    pipelineUniforms_.insert(it.key(), it.value());
                }
            }
        }
    }

    // reference/07 palette expansion — implemented in expander.cpp
    // directly (small, single caller); table lives inline below.
    static JsObject expandPaletteVectors(int index);

    // reference/03 §5.1
    void mapInputs(const JsObject& effectDef, const JsObject& passDef, const JsObject& step,
                    const JsObject& stepArgs, const JsText& nodeId, const JsObject& plan, int passIndex,
                    const JsVector<PassKeyOrder>& keyOrders, ExpandedPass& pass) {
        const JsObject inputs = passDef.value(JsText(u"inputs")).toObject();
        if (inputs.isEmpty()) return;
        JsList order = (passIndex < std::ssize(keyOrders) && keyOrders.at(passIndex).inputs.size() == inputs.size())
                                 ? keyOrders.at(passIndex).inputs
                                 : inputs.keys();

        for (const JsText& uniformName : order) {
            const JsValue texRefVal = inputs.value(uniformName);
            if (!texRefVal.isString()) continue;
            const JsText texRef = texRefVal.toString();

            bool intPrefixOk = false;
            if (texRef.size() >= 2 && texRef.at(0) == u'o') {
                const char16_t c1 = texRef.at(1);
                intPrefixOk = c1 >= u'0' && c1 <= u'9';
            }
            const bool isPipelineInput = texRef == JsText(u"inputTex") || intPrefixOk;

            JsText resolved;
            if (isPipelineInput) {
                resolved = !currentInput_.isEmpty() ? currentInput_ : texRef;
            } else if (texRef == JsText(u"inputTex3d")) {
                resolved = !currentInput3d_.isEmpty() ? currentInput3d_ : texRef;
            } else if (texRef == JsText(u"inputGeo")) {
                resolved = !currentInputGeo_.isEmpty() ? currentInputGeo_ : texRef;
            } else if (texRef == JsText(u"inputXyz")) {
                resolved = !currentInputXyz_.isEmpty() ? currentInputXyz_ : texRef;
            } else if (texRef == JsText(u"inputVel")) {
                resolved = !currentInputVel_.isEmpty() ? currentInputVel_ : texRef;
            } else if (texRef == JsText(u"inputRgba")) {
                resolved = !currentInputRgba_.isEmpty() ? currentInputRgba_ : texRef;
            } else if (texRef == JsText(u"noise")) {
                resolved = JsText(u"global_noise");
            } else if (texRef == JsText(u"midiNoteGrid")) {
                resolved = JsText(u"midiNoteGrid");
            } else if (texRef == JsText(u"feedback") || texRef == JsText(u"selfTex")) {
                const JsValue writeVal = plan.value(JsText(u"write"));
                if (writeVal.isObject()) {
                    const JsObject w = writeVal.toObject();
                    const JsText outName = w.value(JsText(u"name")).toString();
                    const JsText outKind = w.contains(JsText(u"kind")) && w.value(JsText(u"kind")).isString()
                                                 ? w.value(JsText(u"kind")).toString()
                                                 : JsText(u"output");
                    const JsText prefix = outKind == JsText(u"feedback") ? JsText(u"feedback") : JsText(u"global");
                    resolved = prefix + u'_' + outName;
                } else {
                    resolved = !currentInput_.isEmpty() ? currentInput_ : JsText(u"global_inputTex");
                }
            } else if (effectDef.value(JsText(u"externalTexture")).isString()
                       && texRef == effectDef.value(JsText(u"externalTexture")).toString()) {
                resolved = !stepStateKey_.isEmpty()
                    ? (stepStateKey_ + u'_' + texRef)
                    : (texRef + JsText(u"_step_") + JsText::fromLatin1(std::to_string(step.value(u"temp").toInt()).c_str()));
                recordState(texRef, resolved, true);
                if (!mediaStepIds_.contains(resolved)) {
                    mediaStepIds_.insert(resolved);
                    JsObject media;
                    media.insert(JsText(u"textureId"), resolved);
                    media.insert(JsText(u"uniform"), uniformName);
                    media.insert(JsText(u"stepIndex"), step.value(JsText(u"temp")));
                    media.insert(JsText(u"effect"), step.value(JsText(u"op")));
                    mediaSteps_.append(media);
                }
            } else if (inlineBoundInputs_.contains(texRef)) {
                resolved = inlineBoundInputs_.value(texRef);
            } else if (shouldInheritParticleSurface(texRef)
                       && ((texRef == JsText(u"heightTex") && !currentParticleHeightTex_.isEmpty())
                           || (texRef == JsText(u"diffuseTex") && !currentParticleDiffuseTex_.isEmpty()))) {
                resolved = (texRef == JsText(u"heightTex"))
                    ? currentParticleHeightTex_
                    : currentParticleDiffuseTex_;
            } else if (stepArgs.contains(texRef)) {
                const JsValue arg = stepArgs.value(texRef);
                if (arg.isNull() || arg.isUndefined()) {
                    continue; // intentionally unbound
                }
                if (arg.isObject()) {
                    const JsObject a = arg.toObject();
                    const JsText kind = a.value(JsText(u"kind")).toString();
                    if (kind == JsText(u"temp")) {
                        resolved = textureMap_.value(nodeIdOf(a.value(JsText(u"index")).toInt()) + JsText(u"_out"));
                        if (resolved.isEmpty()) {
                            // JS assigns an undefined property here. It is
                            // omitted by JSON.stringify, but the allocator
                            // still sees it when compiling the graph.
                            pass.inputs.append({uniformName, JsText()});
                            continue;
                        }
                    } else if (kind == JsText(u"pipeline")
                               && (a.value(JsText(u"name")).toString() == JsText(u"inputTex")
                                   || a.value(JsText(u"name")).toString() == JsText(u"inputColor"))) {
                        resolved = !currentInput_.isEmpty() ? currentInput_ : a.value(JsText(u"name")).toString();
                    } else if (kind == JsText(u"output") || kind == JsText(u"source") || kind == JsText(u"vol")
                               || kind == JsText(u"geo") || kind == JsText(u"xyz") || kind == JsText(u"vel")
                               || kind == JsText(u"rgba")) {
                        const JsText name = a.value(JsText(u"name")).toString();
                        resolved = name == JsText(u"none") ? JsText(u"none") : (JsText(u"global_") + name);
                    }
                } else if (arg.isString()) {
                    resolved = resolveGlobalSurfaceRef(arg.toString());
                }
            } else if (effectDef.value(JsText(u"globals")).toObject().value(texRef).toObject().contains(JsText(u"default"))
                       && !isMissing(effectDef.value(JsText(u"globals")).toObject().value(texRef).toObject().value(JsText(u"default")))) {
                const JsValue defaultValJson = effectDef.value(JsText(u"globals")).toObject().value(texRef).toObject().value(JsText(u"default"));
                if (defaultValJson.isString()) {
                    const JsText defaultVal = defaultValJson.toString();
                    if (defaultVal == JsText(u"none")) {
                        resolved = JsText(u"none");
                    } else if (defaultVal == JsText(u"inputTex") || defaultVal == JsText(u"inputColor")) {
                        resolved = !currentInput_.isEmpty() ? currentInput_ : defaultVal;
                    } else if (isSurfaceRef(defaultVal)) {
                        resolved = JsText(u"global_") + defaultVal;
                    } else if (defaultVal.startsWith(JsText(u"global_"))) {
                        resolved = scopeChainTex(defaultVal, nodeId);
                    } else {
                        resolved = defaultVal;
                    }
                } else {
                    // non-string default for a texRef key with no other match: reference
                    // falls through to the generic branches below since GlobalHasDefault
                    // (JS) only matches STRING defaults implicitly via the branches that
                    // follow (`defaultVal === 'none'` etc. all assume a string). A numeric
                    // default here is not a valid surface ref; fall through to node-local.
                    resolved = stepStateId_ + u'_' + texRef;
                }
            } else if (texRef.startsWith(JsText(u"global_"))) {
                resolved = scopeChainTex(texRef, nodeId);
            } else if (texRef == JsText(u"outputTex")) {
                resolved = nodeId + JsText(u"_out");
            } else {
                resolved = stepStateId_ + u'_' + texRef;
            }

            if (!resolved.isEmpty()) pass.inputs.append({uniformName, resolved});
        }
    }

    static bool isSurfaceRef(const JsText& s) {
        if (s.empty() || s.back() < u'0' || s.back() > u'7') return false;
        const JsText prefix(s.substr(0, s.size() - 1));
        return prefix == u"o" || prefix == u"vol" || prefix == u"geo" ||
               prefix == u"xyz" || prefix == u"vel" || prefix == u"rgba";
    }

    static JsText resolveGlobalSurfaceRef(const JsText& name) {
        if (name == JsText(u"none")) return name;
        if (name.startsWith(JsText(u"global_"))) return name;
        if (isSurfaceRef(name)) return JsText(u"global_") + name;
        return name;
    }

    // Maps storage texture targets into the names sampled inputs and render
    // outputs use. A pass that writes only through storage has no outputs.
    void mapStorageTextures(const JsObject& passDef, const JsText& nodeId, const JsObject& plan, int passIndex,
                            int passCount, int stepPos, ExpandedPass& pass) {
        const JsValue declared = passDef.value(JsText(u"storageTextures"));
        if (!declared.isObject()) return;
        const JsObject targets = declared.toObject();
        const JsArray chain = plan.value(JsText(u"chain")).toArray();
        const bool isLastPass = passIndex == passCount - 1;
        auto writeTarget = [&](const JsObject& target, const JsValue& kind) {
            lastWrittenSurface_ = target.value(JsText(u"name")).toString();
            return JsText((kind.toString() == JsText(u"feedback") ? JsText(u"feedback_") : JsText(u"global_"))
                          + lastWrittenSurface_);
        };
        JsObject mapped;
        for (auto it = targets.constBegin(); it != targets.constEnd(); ++it) {
            const JsText texRef = it.value().toString();
            if (texRef.isEmpty()) continue;
            JsText virtualTex;
            if (texRef == JsText(u"outputTex")) {
                // The last pass writes straight to the surface that a write()
                // after this step, or the chain's own write, names.
                JsObject inlineWrite;
                if (isLastPass && stepPos + 1 < std::ssize(chain)) {
                    const JsObject next = chain.at(stepPos + 1).toObject();
                    if (next.value(JsText(u"builtin")).toBool(false) && next.value(JsText(u"op")) == JsText(u"_write")) {
                        inlineWrite = next.value(JsText(u"args")).toObject().value(JsText(u"tex")).toObject();
                    }
                }
                const JsValue write = plan.value(JsText(u"write"));
                if (!inlineWrite.isEmpty() && inlineWrite.value(JsText(u"name")) != JsText(u"none")) {
                    virtualTex = writeTarget(inlineWrite, inlineWrite.value(JsText(u"kind")));
                } else if (isLastPass && stepPos == std::ssize(chain) - 1 && write.isObject()) {
                    virtualTex = writeTarget(write.toObject(), write.toObject().value(JsText(u"kind")));
                } else {
                    virtualTex = nodeId + JsText(u"_out");
                }
                textureMap_.insert(nodeId + JsText(u"_out"), virtualTex);
            } else if (texRef.startsWith(JsText(u"global_"))) {
                virtualTex = scopeChainTex(texRef, nodeId);
            } else {
                virtualTex = stepStateId_ + u'_' + texRef;
                if (textureSpecs_.contains(virtualTex)) {
                    JsObject spec = textureSpecs_.value(virtualTex).toObject();
                    JsArray usage = spec.value(JsText(u"usage")).isArray()
                        ? spec.value(JsText(u"usage")).toArray()
                        : JsArray{JsText(u"render"), JsText(u"sample"), JsText(u"copySrc"), JsText(u"copyDst")};
                    const JsValue storage = JsText(u"storage");
                    if (std::find(usage.begin(), usage.end(), storage) == usage.end()) usage.append(storage);
                    spec.insert(JsText(u"usage"), usage);
                    textureSpecs_.insert(virtualTex, spec);
                }
            }
            mapped.insert(it.key(), virtualTex);
        }
        pass.storageTextures = mapped;
        pass.hasOutputs = passDef.value(JsText(u"outputs")).isObject();
    }

    // reference/03 §5.2 + §5.3 last-pass-to-surface optimization.
    void mapOutputs(const JsObject& passDef, const JsText& nodeId, const JsObject& plan, int passIndex,
                     int passCount, int stepPos, const JsVector<PassKeyOrder>& keyOrders, ExpandedPass& pass) {
        const JsObject outputs = passDef.value(JsText(u"outputs")).toObject();
        if (outputs.isEmpty()) return;
        JsList order = (passIndex < std::ssize(keyOrders) && keyOrders.at(passIndex).outputs.size() == outputs.size())
                                 ? keyOrders.at(passIndex).outputs
                                 : outputs.keys();

        const JsArray chain = plan.value(JsText(u"chain")).toArray();
        const bool isLastStep = stepPos == std::ssize(chain) - 1;
        const bool isLastPass = passIndex == passCount - 1;
        const JsValue writeVal = plan.value(JsText(u"write"));

        for (const JsText& attachment : order) {
            const JsValue texRefVal = outputs.value(attachment);
            if (!texRefVal.isString()) continue;
            const JsText texRef = texRefVal.toString();
            JsText virtualTex;

            if (texRef == JsText(u"outputTex")) {
                if (isLastStep && isLastPass && writeVal.isObject()) {
                    const JsObject w = writeVal.toObject();
                    const JsText outName = w.value(JsText(u"name")).toString();
                    const JsText outKind = w.contains(JsText(u"kind")) && w.value(JsText(u"kind")).isString()
                                                 ? w.value(JsText(u"kind")).toString()
                                                 : JsText(u"output");
                    const JsText prefix = outKind == JsText(u"feedback") ? JsText(u"feedback") : JsText(u"global");
                    virtualTex = prefix + u'_' + outName;
                    lastWrittenSurface_ = outName;
                } else {
                    virtualTex = nodeId + JsText(u"_out");
                }
                textureMap_.insert(virtualTex, virtualTex);
                textureMap_.insert(nodeId + JsText(u"_out"), virtualTex);
            } else if (texRef == JsText(u"outputTex3d")) {
                virtualTex = nodeId + JsText(u"_out3d");
                textureMap_.insert(nodeId + JsText(u"_out3d"), virtualTex);
            } else if (texRef == JsText(u"outputXyz")) {
                virtualTex = nodeId + JsText(u"_outXyz");
                textureMap_.insert(nodeId + JsText(u"_outXyz"), virtualTex);
            } else if (texRef == JsText(u"outputVel")) {
                virtualTex = nodeId + JsText(u"_outVel");
                textureMap_.insert(nodeId + JsText(u"_outVel"), virtualTex);
            } else if (texRef == JsText(u"outputRgba")) {
                virtualTex = nodeId + JsText(u"_outRgba");
                textureMap_.insert(nodeId + JsText(u"_outRgba"), virtualTex);
            } else if (texRef == JsText(u"inputTex3d")) {
                virtualTex = !currentInput3d_.isEmpty() ? currentInput3d_ : (nodeId + JsText(u"_inputTex3d"));
            } else if (texRef == JsText(u"inputGeo")) {
                virtualTex = !currentInputGeo_.isEmpty() ? currentInputGeo_ : (nodeId + JsText(u"_inputGeo"));
            } else if (texRef == JsText(u"inputXyz")) {
                virtualTex = !currentInputXyz_.isEmpty() ? currentInputXyz_ : (nodeId + JsText(u"_inputXyz"));
            } else if (texRef == JsText(u"inputVel")) {
                virtualTex = !currentInputVel_.isEmpty() ? currentInputVel_ : (nodeId + JsText(u"_inputVel"));
            } else if (texRef == JsText(u"inputRgba")) {
                virtualTex = !currentInputRgba_.isEmpty() ? currentInputRgba_ : (nodeId + JsText(u"_inputRgba"));
            } else if (texRef.startsWith(JsText(u"global_"))) {
                virtualTex = scopeChainTex(texRef, nodeId);
            } else if (texRef.startsWith(JsText(u"feedback_"))) {
                virtualTex = texRef;
            } else {
                virtualTex = stepStateId_ + u'_' + texRef;
            }

            pass.outputs.append({attachment, virtualTex});
        }
    }
};

// ---------------------------------------------------------------------
// Palette expansion (reference/03 §7, shaders/src/runtime/
// palette-expansion.js — read in full, table transcribed verbatim
// including the non-round floats per that file's own §7 hazard warning).
// Legacy classicNoisedeck support only; a `type:'palette'` global holds a
// 1-based index. mode: 0=none,1=hsv,2=oklab,3=rgb (already in
// classicNoisedeck convention, NOT the same numbering as the modern
// filter/palette 0=rgb/1=hsv/2=oklab — see palette-expansion.js header).
// ---------------------------------------------------------------------

struct PaletteEntry {
    double amp[3];
    double freq[3];
    double offset[3];
    double phase[3];
    int mode;
};

const PaletteEntry kPalettes[55] = {
    /* 1  seventiesShirt */ {{0.76, 0.88, 0.37}, {1, 1, 1}, {0.93, 0.97, 0.52}, {0.21, 0.41, 0.56}, 3},
    /* 2  fiveG          */ {{0.56851584, 0.7740668, 0.23485267}, {1, 1, 1}, {0.5, 0.5, 0.5}, {0.727029, 0.08039695, 0.10427457}, 3},
    /* 3  afterimage     */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.5, 0.5, 0.5}, {0.3, 0.2, 0.2}, 3},
    /* 4  barstow        */ {{0.45, 0.2, 0.1}, {1, 1, 1}, {0.7, 0.2, 0.2}, {0.5, 0.4, 0.0}, 3},
    /* 5  bloob          */ {{0.09, 0.59, 0.48}, {1, 1, 1}, {0.2, 0.31, 0.98}, {0.88, 0.4, 0.33}, 3},
    /* 6  blueSkies      */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.1, 0.4, 0.7}, {0.1, 0.1, 0.1}, 3},
    /* 7  brushedMetal   */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.5, 0.5, 0.5}, {0.0, 0.1, 0.2}, 3},
    /* 8  burningSky     */ {{0.7259015, 0.7004237, 0.9494409}, {1, 1, 1}, {0.63290054, 0.37883538, 0.29405284}, {0.0, 0.1, 0.2}, 3},
    /* 9  california     */ {{0.94, 0.33, 0.27}, {1, 1, 1}, {0.74, 0.37, 0.73}, {0.44, 0.17, 0.88}, 3},
    /* 10 columbia       */ {{1.0, 0.7, 1.0}, {1, 1, 1}, {1.0, 0.4, 0.9}, {0.4, 0.5, 0.6}, 3},
    /* 11 cottonCandy    */ {{0.51, 0.39, 0.41}, {1, 1, 1}, {0.59, 0.53, 0.94}, {0.15, 0.41, 0.46}, 3},
    /* 12 darkSatin      */ {{0.0, 0.0, 0.51}, {1, 1, 1}, {0.0, 0.0, 0.43}, {0.0, 0.0, 0.36}, 1},
    /* 13 dealerHat      */ {{0.83, 0.45, 0.19}, {1, 1, 1}, {0.79, 0.45, 0.35}, {0.28, 0.91, 0.61}, 3},
    /* 14 dreamy         */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.5, 0.5, 0.5}, {0.0, 0.2, 0.25}, 3},
    /* 15 eventHorizon   */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.22, 0.48, 0.62}, {0.1, 0.3, 0.2}, 3},
    /* 16 ghostly        */ {{0.02, 0.92, 0.76}, {1, 1, 1}, {0.51, 0.49, 0.51}, {0.71, 0.23, 0.66}, 1},
    /* 17 grayscale      */ {{0.5, 0.5, 0.5}, {2, 2, 2}, {0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, 3},
    /* 18 hazySunset     */ {{0.79, 0.56, 0.22}, {1, 1, 1}, {0.96, 0.5, 0.49}, {0.15, 0.98, 0.87}, 3},
    /* 19 heatmap        */ {{0.75804377, 0.62868536, 0.2227562}, {1, 1, 1}, {0.35536355, 0.12935615, 0.17060602}, {0.0, 0.25, 0.5}, 3},
    /* 20 hypercolor     */ {{0.79, 0.5, 0.23}, {1, 1, 1}, {0.75, 0.47, 0.45}, {0.08, 0.84, 0.16}, 3},
    /* 21 jester         */ {{0.7, 0.81, 0.73}, {1, 1, 1}, {0.1, 0.22, 0.27}, {0.99, 0.12, 0.94}, 3},
    /* 22 justBlue       */ {{0.5, 0.5, 0.5}, {0.0, 0.0, 1.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 23 justCyan       */ {{0.5, 0.5, 0.5}, {0.0, 1.0, 1.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 24 justGreen      */ {{0.5, 0.5, 0.5}, {0.0, 1.0, 0.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 25 justPurple     */ {{0.5, 0.5, 0.5}, {1.0, 0.0, 1.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 26 justRed        */ {{0.5, 0.5, 0.5}, {1.0, 0.0, 0.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 27 justYellow     */ {{0.5, 0.5, 0.5}, {1.0, 1.0, 0.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    /* 28 mars           */ {{0.74, 0.33, 0.09}, {1, 1, 1}, {0.62, 0.2, 0.2}, {0.2, 0.1, 0.0}, 3},
    /* 29 modesto        */ {{0.56, 0.68, 0.39}, {1, 1, 1}, {0.72, 0.07, 0.62}, {0.25, 0.4, 0.41}, 3},
    /* 30 moss           */ {{0.78, 0.39, 0.07}, {1, 1, 1}, {0.0, 0.53, 0.33}, {0.94, 0.92, 0.9}, 3},
    /* 31 neptune        */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.2, 0.64, 0.62}, {0.15, 0.2, 0.3}, 3},
    /* 32 netOfGems      */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.64, 0.12, 0.84}, {0.1, 0.25, 0.15}, 3},
    /* 33 organic        */ {{0.42, 0.42, 0.04}, {1, 1, 1}, {0.47, 0.27, 0.27}, {0.41, 0.14, 0.11}, 3},
    /* 34 papaya         */ {{0.65, 0.4, 0.11}, {1, 1, 1}, {0.72, 0.45, 0.08}, {0.71, 0.8, 0.84}, 3},
    /* 35 radioactive    */ {{0.62, 0.79, 0.11}, {1, 1, 1}, {0.22, 0.56, 0.17}, {0.15, 0.1, 0.25}, 3},
    /* 36 royal          */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.41, 0.22, 0.67}, {0.2, 0.25, 0.2}, 3},
    /* 37 santaCruz      */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.5, 0.5, 0.5}, {0.25, 0.5, 0.75}, 3},
    /* 38 sherbet        */ {{0.6059281, 0.17591387, 0.17166573}, {1, 1, 1}, {0.5224456, 0.3864609, 0.36020845}, {0.0, 0.25, 0.5}, 3},
    /* 39 sherbetDouble  */ {{0.6059281, 0.17591387, 0.17166573}, {2, 2, 2}, {0.5224456, 0.3864609, 0.36020845}, {0.0, 0.25, 0.5}, 3},
    /* 40 silvermane     */ {{0.42, 0.0, 0.0}, {2, 2, 2}, {0.45, 0.5, 0.42}, {0.63, 1.0, 1.0}, 2},
    /* 41 skykissed      */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.83, 0.6, 0.63}, {0.3, 0.1, 0.0}, 3},
    /* 42 solaris        */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.6, 0.4, 0.1}, {0.3, 0.2, 0.1}, 3},
    /* 43 spooky         */ {{0.46, 0.73, 0.19}, {1, 1, 1}, {0.27, 0.79, 0.78}, {0.27, 0.16, 0.04}, 2},
    /* 44 springtime     */ {{0.67, 0.25, 0.27}, {1, 1, 1}, {0.74, 0.48, 0.46}, {0.07, 0.79, 0.39}, 3},
    /* 45 sproingtime    */ {{0.9, 0.43, 0.34}, {1, 1, 1}, {0.56, 0.69, 0.32}, {0.03, 0.8, 0.4}, 3},
    /* 46 sulphur        */ {{0.73, 0.36, 0.52}, {1, 1, 1}, {0.78, 0.68, 0.15}, {0.74, 0.93, 0.28}, 3},
    /* 47 summoning      */ {{1.0, 0.0, 0.8}, {1, 1, 1}, {0.0, 0.0, 0.0}, {0.0, 0.5, 0.1}, 3},
    /* 48 superhero      */ {{1.0, 0.25, 0.5}, {0.5, 0.5, 0.5}, {0.0, 0.0, 0.25}, {0.5, 0.0, 0.0}, 3},
    /* 49 toxic          */ {{0.5, 0.5, 0.5}, {1, 1, 1}, {0.26, 0.57, 0.03}, {0.0, 0.1, 0.3}, 3},
    /* 50 tropicalia     */ {{0.28, 0.08, 0.65}, {1, 1, 1}, {0.48, 0.6, 0.03}, {0.1, 0.15, 0.3}, 2},
    /* 51 tungsten       */ {{0.65, 0.93, 0.73}, {1, 1, 1}, {0.31, 0.21, 0.27}, {0.43, 0.45, 0.48}, 3},
    /* 52 vaporwave      */ {{0.9, 0.76, 0.63}, {1, 1, 1}, {0.0, 0.19, 0.68}, {0.43, 0.23, 0.32}, 3},
    /* 53 vibrant        */ {{0.78, 0.63, 0.68}, {1, 1, 1}, {0.41, 0.03, 0.16}, {0.81, 0.61, 0.06}, 3},
    /* 54 vintage        */ {{0.97, 0.74, 0.23}, {1, 1, 1}, {0.97, 0.38, 0.35}, {0.34, 0.41, 0.44}, 3},
    /* 55 vintagePhoto   */ {{0.68, 0.79, 0.57}, {1, 1, 1}, {0.56, 0.35, 0.14}, {0.73, 0.9, 0.99}, 3},
};

JsObject Expander::expandPaletteVectors(int index) {
    if (index <= 0 || index > 55) return JsObject();
    const PaletteEntry& e = kPalettes[index - 1];
    auto vec3 = [](const double v[3]) {
        JsArray a;
        a.append(v[0]);
        a.append(v[1]);
        a.append(v[2]);
        return a;
    };
    JsObject out;
    out.insert(JsText(u"paletteOffset"), vec3(e.offset));
    out.insert(JsText(u"paletteAmp"), vec3(e.amp));
    out.insert(JsText(u"paletteFreq"), vec3(e.freq));
    out.insert(JsText(u"palettePhase"), vec3(e.phase));
    out.insert(JsText(u"paletteMode"), e.mode);
    return out;
}

} // namespace

ExpandResult expand(const JsObject& validated, const EffectRegistry& registry, const JsObject& options) {
    return expand(validated, registry, options, nullptr);
}

ExpandResult expand(const JsObject& validated, const EffectRegistry& registry, const JsObject& options,
                    const Legacy1xEdition* legacyEdition) {
    Expander expander(registry, options, legacyEdition);
    const JsArray plans = validated.value(JsText(u"plans")).toArray();
    const JsValue render = validated.value(JsText(u"render"));
    return expander.run(plans, render, validated.value(JsText(u"shaders")));
}

Value toRawPassJson(const ExpandedPass& pass) {
    JsObject out;
    out.insert(JsText(u"id"), pass.id);
    out.insert(JsText(u"program"), pass.program);

    if (pass.isBlit) {
        out.insert(JsText(u"type"), JsText(u"render"));
    } else {
        if (!pass.entryPoint.isUndefined()) out.insert(JsText(u"entryPoint"), pass.entryPoint);
        if (!pass.drawMode.isUndefined()) out.insert(JsText(u"drawMode"), pass.drawMode);
        if (!pass.drawBuffers.isUndefined()) out.insert(JsText(u"drawBuffers"), pass.drawBuffers);
        if (!pass.count.isUndefined()) out.insert(JsText(u"count"), pass.count);
        if (!pass.countUniform.isUndefined()) out.insert(JsText(u"countUniform"), pass.countUniform);
        if (!pass.repeat.isUndefined()) out.insert(JsText(u"repeat"), pass.repeat);
        if (!pass.blend.isUndefined()) out.insert(JsText(u"blend"), pass.blend);
        if (!pass.conditions.isUndefined()) out.insert(JsText(u"conditions"), pass.conditions);
        if (!pass.workgroups.isUndefined()) out.insert(JsText(u"workgroups"), pass.workgroups);
        if (!pass.storageBuffers.isUndefined()) out.insert(JsText(u"storageBuffers"), pass.storageBuffers);
        if (!pass.storageTextures.isUndefined()) out.insert(JsText(u"storageTextures"), pass.storageTextures);
        // Pass-field propagation (reference fa83eeabf): the same five
        // fields the reference copies, serialized only when authored.
        if (!pass.passName.isUndefined()) out.insert(JsText(u"name"), pass.passName);
        if (!pass.passType.isUndefined()) out.insert(JsText(u"type"), pass.passType);
        if (!pass.clear.isUndefined()) out.insert(JsText(u"clear"), pass.clear);
        if (!pass.viewport.isUndefined()) out.insert(JsText(u"viewport"), pass.viewport);
        if (!pass.samplerTypes.isUndefined()) out.insert(JsText(u"samplerTypes"), pass.samplerTypes);
    }

    JsObject inputs;
    for (const auto& kv : pass.inputs) {
        if (!kv.second.isEmpty()) inputs.insert(kv.first, kv.second);
    }
    out.insert(JsText(u"inputs"), inputs);
    if (pass.hasOutputs) {
        JsObject outputs;
        for (const auto& kv : pass.outputs) outputs.insert(kv.first, kv.second);
        out.insert(JsText(u"outputs"), outputs);
    }
    out.insert(JsText(u"uniforms"), pass.uniforms);

    if (pass.isBlit) {
        if (!pass.nodeId.isUndefined()) out.insert(JsText(u"nodeId"), pass.nodeId);
        if (!pass.stepIndex.isUndefined()) out.insert(JsText(u"stepIndex"), pass.stepIndex);
    } else {
        out.insert(JsText(u"effectKey"), pass.effectKey);
        out.insert(JsText(u"effectFunc"), pass.effectFunc);
        out.insert(JsText(u"effectNamespace"), pass.effectNamespace);
        out.insert(JsText(u"nodeId"), pass.nodeId);
        if (!pass.stateId.isEmpty()) out.insert(JsText(u"stateId"), pass.stateId);
        out.insert(JsText(u"stepIndex"), pass.stepIndex);
        if (pass.inheritsVolumeSize) out.insert(JsText(u"inheritsVolumeSize"), true);
        if (pass.inheritsStateSize) out.insert(JsText(u"inheritsStateSize"), true);
        if (pass.hasUniformSpecs) out.insert(JsText(u"uniformSpecs"), pass.uniformSpecs);
        if (!pass.uniformAliases.isEmpty()) out.insert(JsText(u"uniformAliases"), pass.uniformAliases);
        if (!pass.scopedParams.isEmpty()) out.insert(JsText(u"scopedParams"), pass.scopedParams);
        if (!pass.inlineInputs.isEmpty()) out.insert(JsText(u"inlineInputs"), pass.inlineInputs);
    }
    return out.raw();
}

Object expandResultJson(const ExpandResult& expanded) {
    Array passes;
    passes.reserve(expanded.passes.size());
    for (const auto& pass : expanded.passes) passes.push_back(toRawPassJson(pass));
    Object out;
    out.set(u"passes", Value(std::move(passes)));
    out.set(u"errors", expanded.errors.raw());
    out.set(u"programs", expanded.programs.raw());
    out.set(u"textureSpecs", expanded.textureSpecs.raw());
    out.set(u"renderSurface", expanded.renderSurface.raw());
    out.set(u"mediaSteps", expanded.mediaSteps.raw());
    out.set(u"elementKeys", expanded.elementKeys.raw());
    out.set(u"stepStateKeys", expanded.stepStateKeys.raw());
    out.set(u"cooperatingBindings", expanded.cooperatingBindings.raw());
    return out;
}

} // namespace libnoisemaker
