#include "core/catalog/legacy_1x.h"

#include "core/catalog/catalog.h"
#include "core/graph/dsl_compiler.h"
#include "core/value/json.h"

#include <memory>
#include <mutex>
#include <unordered_map>

namespace libnoisemaker {

namespace {

[[noreturn]] void throwUnsupportedEdition(const JsText& message) {
    JsObject err;
    err.insert(JsText(u"code"), JsText(u"ERR_UNSUPPORTED_SHADERS_EDITION"));
    err.insert(JsText(u"message"), message);
    JsArray errors;
    errors.append(err);
    throw CompilationError(JsText(u"ERR_UNSUPPORTED_SHADERS_EDITION"), JsArray(), errors);
}

struct Legacy1xStore {
    JsObject lineMap;
    JsObject editions;
    JsObject catalogBlobs;
    JsObject shaderBlobs;
    std::mutex cacheMutex;
    std::unordered_map<std::string, std::unique_ptr<Legacy1xEdition>> editionCache;
};

Legacy1xStore& loadStore() {
    static std::mutex initMutex;
    static std::unique_ptr<Legacy1xStore> store;
    std::lock_guard<std::mutex> lock(initMutex);
    if (store) return *store;

    const CatalogFile* editionsFile = legacy_1x_find("legacy_1x/editions.json");
    const CatalogFile* catalogFile = legacy_1x_find("legacy_1x/catalog.json");
    const CatalogFile* shadersFile = legacy_1x_find("legacy_1x/shaders.json");
    if (!editionsFile || !catalogFile || !shadersFile) {
        throwUnsupportedEdition(JsText(u"ERR_UNSUPPORTED_SHADERS_EDITION: bundled legacy 1.x store is missing"));
    }

    auto loaded = std::make_unique<Legacy1xStore>();
    try {
        const JsObject editionsDoc = JsValue(json::parse(editionsFile->bytes)).toObject();
        loaded->lineMap = editionsDoc.value(JsText(u"lineMap")).toObject();
        loaded->editions = editionsDoc.value(JsText(u"editions")).toObject();
        loaded->catalogBlobs = JsValue(json::parse(catalogFile->bytes)).toObject();
        loaded->shaderBlobs = JsValue(json::parse(shadersFile->bytes)).toObject();
    } catch (const std::exception&) {
        throwUnsupportedEdition(JsText(u"ERR_UNSUPPORTED_SHADERS_EDITION: bundled legacy 1.x store is corrupt"));
    }
    if (loaded->editions.isEmpty()) {
        throwUnsupportedEdition(JsText(u"ERR_UNSUPPORTED_SHADERS_EDITION: bundled legacy 1.x store has no editions"));
    }
    store = std::move(loaded);
    return *store;
}

}  // namespace

JsText resolveLegacy1xEdition(const JsText& requested) {
    if (requested.isEmpty()) {
        throwUnsupportedEdition(JsText(u"ERR_UNSUPPORTED_SHADERS_EDITION: empty shaders edition"));
    }
    Legacy1xStore& store = loadStore();
    JsText canonical;
    const JsValue mapped = store.lineMap.value(requested);
    if (mapped.isString() && !mapped.toString().isEmpty()) {
        canonical = mapped.toString();
    } else if (store.editions.contains(requested)) {
        canonical = requested;
    }
    if (canonical.isEmpty() || !store.editions.contains(canonical)) {
        throwUnsupportedEdition(
            JsText(u"ERR_UNSUPPORTED_SHADERS_EDITION: shaders edition '") + requested + u"' is not bundled");
    }
    return canonical;
}

const Legacy1xEdition& getLegacy1xEdition(const JsText& requested) {
    const JsText canonical = resolveLegacy1xEdition(requested);
    const std::string canonicalKey = canonical.toStdString();
    Legacy1xStore& store = loadStore();

    std::lock_guard<std::mutex> lock(store.cacheMutex);
    if (auto it = store.editionCache.find(canonicalKey); it != store.editionCache.end()) {
        return *it->second;
    }

    const JsObject edObj = store.editions.value(canonical).toObject();
    auto built = std::make_unique<Legacy1xEdition>();
    built->edition = canonical;
    built->tag = edObj.value(JsText(u"tag")).toString();
    built->revision = edObj.value(JsText(u"revision")).toString();
    built->contentDigest = edObj.value(JsText(u"contentDigest")).toString();

    JsObject defs;
    const JsArray effectsArr = edObj.value(JsText(u"effects")).toArray();
    for (const JsValue& refVal : effectsArr) {
        const JsObject ref = refVal.toObject();
        const JsText key = ref.value(JsText(u"key")).toString();
        const JsText ns = ref.value(JsText(u"namespace")).toString();
        const JsText func = ref.value(JsText(u"func")).toString();
        const JsText defHash = ref.value(JsText(u"defHash")).toString();

        const JsValue defBlob = store.catalogBlobs.value(defHash);
        if (!defBlob.isString()) {
            throwUnsupportedEdition(
                JsText(u"ERR_UNSUPPORTED_SHADERS_EDITION: missing catalog blob for ") + key + u" in " + canonical);
        }
        defs.insert(key, JsValue(json::parse(defBlob.toString().toStdString())));

        std::map<JsText, JsText> progHashes;
        const JsObject shadersObj = ref.value(JsText(u"shaders")).toObject();
        for (auto sit = shadersObj.constBegin(); sit != shadersObj.constEnd(); ++sit) {
            if (sit.value().isString()) {
                progHashes.emplace(sit.key(), sit.value().toString());
            }
        }
        built->shaderIndex[key] = progHashes;
        if (!ns.isEmpty() && !func.isEmpty()) {
            const JsText altKey = ns + u'/' + func;
            if (altKey != key) {
                built->shaderIndex[altKey] = std::move(progHashes);
            }
        }
    }
    built->registry.loadDefinitions(defs.raw());

    const Legacy1xEdition& ref = *built;
    store.editionCache.emplace(canonicalKey, std::move(built));
    return ref;
}

EffectRegistry buildLegacy1xRegistryWithUserOverlay(const Legacy1xEdition& edition,
                                                    const EffectRegistry& callerRegistry) {
    EffectRegistry overlaid = edition.registry;
    overlaid.overlayUserEffectsFrom(callerRegistry);
    return overlaid;
}

std::optional<JsText> lookupLegacy1xShader(const Legacy1xEdition& edition,
                                           const JsText& effectId,
                                           const JsText& progName) {
    const auto eit = edition.shaderIndex.find(effectId);
    if (eit == edition.shaderIndex.end()) return std::nullopt;
    const auto pit = eit->second.find(progName);
    if (pit == eit->second.end()) return std::nullopt;
    Legacy1xStore& store = loadStore();
    const JsValue blob = store.shaderBlobs.value(pit->second);
    if (!blob.isString()) return std::nullopt;
    return blob.toString();
}

}  // namespace libnoisemaker
