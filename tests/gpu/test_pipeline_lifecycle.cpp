// Pipeline texture recreation lifecycle regression tests (no GPU needed).

#include "core/catalog/catalog.h"
#include "gpu/backend/pipeline.h"
#include "gpu/backend/recording_device.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <unordered_map>
#include <vector>

namespace {

using libnoisemaker::Array;
using libnoisemaker::JsString;
using libnoisemaker::Object;
using libnoisemaker::Value;
using libnoisemaker::backend::DeviceError;
using libnoisemaker::backend::Extent3D;
using libnoisemaker::backend::Handle;
using libnoisemaker::backend::Pipeline;
using libnoisemaker::backend::RecordingDevice;
using libnoisemaker::backend::TexelCopyTextureInfo;
using libnoisemaker::backend::TextureDescriptor;
using libnoisemaker::backend::TextureViewDescriptor;
using libnoisemaker::backend::WebGPUBackend;

struct AllocFaultState {
    WebGPUBackend* backend = nullptr;
    const JsString* tmpId = nullptr;
    bool armed = false;
    bool inCheck = false;
    bool fired = false;
};

AllocFaultState gAllocFault;

}  // namespace

void* operator new(std::size_t size) {
    if (gAllocFault.armed && !gAllocFault.inCheck && !gAllocFault.fired &&
        gAllocFault.backend != nullptr && gAllocFault.tmpId != nullptr) {
        gAllocFault.inCheck = true;
        const auto& ids = gAllocFault.backend->textureIds();
        const bool registered = std::find(ids.begin(), ids.end(), *gAllocFault.tmpId) != ids.end();
        gAllocFault.inCheck = false;
        if (registered) {
            gAllocFault.fired = true;
            gAllocFault.armed = false;
            throw std::bad_alloc();
        }
    }
    if (size == 0) size = 1;
    void* ptr = std::malloc(size);
    if (!ptr) throw std::bad_alloc();
    return ptr;
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

namespace {

#define NM_CHECK(cond)                                                                      \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                                   \
        }                                                                                   \
    } while (0)

class PreserveTrackingDevice : public RecordingDevice {
public:
    size_t createTextureCalls = 0;
    size_t copyTextureCalls = 0;
    size_t submitCalls = 0;
    size_t failCreateTextureAt = 0;
    size_t failCopyTextureAt = 0;
    size_t failSubmitAt = 0;
    bool failDestroyTexture = false;

    std::vector<Handle> textures;
    std::vector<Handle> views;
    std::vector<Handle> destroyedTextures;
    std::unordered_map<Handle, size_t> releases;

    void resetCounters() {
        createTextureCalls = 0;
        copyTextureCalls = 0;
        submitCalls = 0;
        failCreateTextureAt = 0;
        failCopyTextureAt = 0;
        failSubmitAt = 0;
        failDestroyTexture = false;
    }

    Handle createTexture(const TextureDescriptor& descriptor) override {
        ++createTextureCalls;
        if (failCreateTextureAt > 0 && createTextureCalls == failCreateTextureAt) {
            throw DeviceError(u"createTexture failed");
        }
        const Handle h = RecordingDevice::createTexture(descriptor);
        textures.push_back(h);
        return h;
    }

    Handle createView(Handle texture, const TextureViewDescriptor& descriptor) override {
        const Handle h = RecordingDevice::createView(texture, descriptor);
        views.push_back(h);
        return h;
    }

    void copyTextureToTexture(Handle encoder, const TexelCopyTextureInfo& source,
                              const TexelCopyTextureInfo& destination,
                              const Extent3D& size) override {
        ++copyTextureCalls;
        if (failCopyTextureAt > 0 && copyTextureCalls == failCopyTextureAt) {
            throw DeviceError(u"copyTextureToTexture failed");
        }
        RecordingDevice::copyTextureToTexture(encoder, source, destination, size);
    }

    void submit(const std::vector<Handle>& buffers) override {
        ++submitCalls;
        if (failSubmitAt > 0 && submitCalls == failSubmitAt) {
            throw DeviceError(u"submit failed");
        }
        RecordingDevice::submit(buffers);
    }

    void destroyTexture(Handle texture) override {
        destroyedTextures.push_back(texture);
        if (failDestroyTexture) {
            throw DeviceError(u"destroyTexture failed");
        }
        RecordingDevice::destroyTexture(texture);
    }

    void release(Handle handle) noexcept override {
        releases[handle]++;
        RecordingDevice::release(handle);
    }

    size_t releaseCount(Handle handle) const {
        const auto it = releases.find(handle);
        return it == releases.end() ? 0 : it->second;
    }

    size_t destroyTextureCount(Handle handle) const {
        return size_t(std::count(destroyedTextures.begin(), destroyedTextures.end(), handle));
    }
};

Value makePersistentTextureGraph() {
    Object dimSpec;
    dimSpec.set(u"param", Value(u"sz"));
    dimSpec.set(u"default", Value(16.0));

    Object texSpec;
    texSpec.set(u"width", dimSpec);
    texSpec.set(u"height", std::move(dimSpec));
    texSpec.set(u"format", Value(u"rgba16f"));
    texSpec.set(u"persistent", Value(true));

    Object textures;
    textures.set(u"buf", Value(std::move(texSpec)));

    Object graph;
    graph.set(u"passes", Value(Array{}));
    graph.set(u"programs", Value(Object{}));
    graph.set(u"textures", Value(std::move(textures)));
    return Value(std::move(graph));
}

Value makeSizeUniforms(double sz) {
    Object uniforms;
    uniforms.set(u"sz", Value(sz));
    return Value(std::move(uniforms));
}

void test_recreate_texture_preserving_cleans_up_temp_texture_on_failure() {
    struct Case {
        const char* name;
        size_t failCreateAt;
        size_t failCopyAt;
        size_t failSubmitAt;
        bool expectsTmpAllocated;
    };

    const Case cases[] = {
        {"copyOut", 0, 1, 0, true},
        {"createTarget", 2, 0, 0, true},
        {"copyBack", 0, 0, 2, true},
        {"createTmp", 1, 0, 0, false},
    };

    for (const Case& tc : cases) {
        PreserveTrackingDevice device;
        WebGPUBackend backend(device);
        Pipeline pipeline(makePersistentTextureGraph(), backend, Pipeline::Options{});
        pipeline.init(16.0, 16.0);

        const size_t texturesBefore = device.textures.size();
        const size_t viewsBefore = device.views.size();
        device.resetCounters();
        device.failCreateTextureAt = tc.failCreateAt;
        device.failCopyTextureAt = tc.failCopyAt;
        device.failSubmitAt = tc.failSubmitAt;

        bool threw = false;
        try {
            pipeline.recreateTextures(makeSizeUniforms(32.0));
        } catch (const DeviceError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(backend.texture(u"buf__preserve_tmp") == nullptr);

        if (tc.expectsTmpAllocated) {
            NM_CHECK(device.textures.size() > texturesBefore);
            NM_CHECK(device.views.size() > viewsBefore);
            const Handle tmpTex = device.textures[texturesBefore];
            const Handle tmpView = device.views[viewsBefore];
            NM_CHECK(device.destroyTextureCount(tmpTex) == 1);
            NM_CHECK(device.releaseCount(tmpTex) == 1);
            NM_CHECK(device.releaseCount(tmpView) == 1);
        } else {
            NM_CHECK(device.textures.size() == texturesBefore);
            NM_CHECK(backend.texture(u"buf") != nullptr);
        }
    }

    // Normal persistent recreation cleans up buf__preserve_tmp and recreates buf at 32x32.
    {
        PreserveTrackingDevice device;
        WebGPUBackend backend(device);
        Pipeline pipeline(makePersistentTextureGraph(), backend, Pipeline::Options{});
        pipeline.init(16.0, 16.0);
        const size_t texturesBefore = device.textures.size();
        const size_t viewsBefore = device.views.size();
        device.resetCounters();

        pipeline.recreateTextures(makeSizeUniforms(32.0));
        NM_CHECK(backend.texture(u"buf__preserve_tmp") == nullptr);
        const auto* resized = backend.texture(u"buf");
        NM_CHECK(resized != nullptr);
        NM_CHECK(libnoisemaker::jsv::strict_equals(resized->width, Value(32.0)));
        NM_CHECK(libnoisemaker::jsv::strict_equals(resized->height, Value(32.0)));
        const Handle tmpTex = device.textures[texturesBefore];
        const Handle tmpView = device.views[viewsBefore];
        NM_CHECK(device.destroyTextureCount(tmpTex) == 1);
        NM_CHECK(device.releaseCount(tmpTex) == 1);
        NM_CHECK(device.releaseCount(tmpView) == 1);
    }

    // Cleanup throw during stack unwinding must not terminate or mask the original error.
    {
        PreserveTrackingDevice device;
        WebGPUBackend backend(device);
        Pipeline pipeline(makePersistentTextureGraph(), backend, Pipeline::Options{});
        pipeline.init(16.0, 16.0);
        const size_t texturesBefore = device.textures.size();
        device.resetCounters();
        device.failCopyTextureAt = 1;
        device.failDestroyTexture = true;

        bool threwOriginal = false;
        try {
            pipeline.recreateTextures(makeSizeUniforms(32.0));
        } catch (const DeviceError& err) {
            threwOriginal = err.message() == u"copyTextureToTexture failed";
        }
        NM_CHECK(threwOriginal);
        const Handle tmpTex = device.textures[texturesBefore];
        NM_CHECK(device.destroyTextureCount(tmpTex) == 1);
    }

    // Allocation failure on the first heap allocation after buf__preserve_tmp is registered
    // must still destroy and release the temporary texture (guard armed with no allocating
    // window after createTexture succeeds).
    {
        PreserveTrackingDevice device;
        WebGPUBackend backend(device);
        Pipeline pipeline(makePersistentTextureGraph(), backend, Pipeline::Options{});
        pipeline.init(16.0, 16.0);
        const size_t texturesBefore = device.textures.size();
        const size_t viewsBefore = device.views.size();
        device.resetCounters();

        const JsString tmpId = u"buf__preserve_tmp";
        const Value uniforms = makeSizeUniforms(32.0);
        gAllocFault = AllocFaultState{&backend, &tmpId, true, false, false};

        bool threwBadAlloc = false;
        try {
            pipeline.recreateTextures(uniforms);
        } catch (const std::bad_alloc&) {
            threwBadAlloc = true;
        }
        const bool faultFired = gAllocFault.fired;
        gAllocFault = AllocFaultState{};

        NM_CHECK(faultFired);
        NM_CHECK(threwBadAlloc);
        NM_CHECK(backend.texture(tmpId) == nullptr);
        NM_CHECK(device.textures.size() > texturesBefore);
        NM_CHECK(device.views.size() > viewsBefore);
        const Handle tmpTex = device.textures[texturesBefore];
        const Handle tmpView = device.views[viewsBefore];
        NM_CHECK(device.destroyTextureCount(tmpTex) == 1);
        NM_CHECK(device.releaseCount(tmpTex) == 1);
        NM_CHECK(device.releaseCount(tmpView) == 1);
    }
}

void test_view_provider_updates() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    Value graph = makePersistentTextureGraph();
    Object program;
    program.set(u"wgsl", Value(u"@fragment fn main() -> @location(0) vec4f { return vec4f(1.0); }"));
    graph.as_object()[u"programs"].as_object().set(u"draw", Value(std::move(program)));
    std::vector<JsString> keys = {u"render.pointsRender", u"render.pointsBillboardRender",
                                  u"render.renderLit3d", u"render.renderLandscape3d", u"render.meshRender"};
    if (libnoisemaker::catalog_find("effects/clouds/apertureAtMidnight.json")) {
        keys.push_back(u"clouds.apertureAtMidnight");
    }
    for (const auto& key : keys) {
        Object pass;
        pass.set(u"id", Value(key));
        pass.set(u"program", Value(u"draw"));
        pass.set(u"effectKey", Value(key));
        pass.set(u"inputs", Value(Object{}));
        Object outputs;
        outputs.set(u"fragColor", Value(u"global_o0"));
        pass.set(u"outputs", Value(std::move(outputs)));
        graph.as_object()[u"passes"].as_array().emplace_back(std::move(pass));
    }
    Pipeline pipeline(std::move(graph), backend, Pipeline::Options{});
    pipeline.init(32, 16);
    NM_CHECK(pipeline.lifecycleEffects() == keys);
    pipeline.render(0.25);
    NM_CHECK(pipeline.lastPassCount() == static_cast<double>(keys.size()));
    const auto& uniforms = pipeline.globalUniforms().as_object();
    NM_CHECK(uniforms.has(u"viewMatrix") && uniforms.find(u"viewMatrix")->as_array().size() == 16);
    NM_CHECK(!uniforms.has(u"imageSize"));
}

void test_element_id_scoped_uniforms_and_caps() {
    PreserveTrackingDevice device;
    WebGPUBackend backend(device);

    Object passA;
    passA.set(u"id", Value(u"pass_a"));
    passA.set(u"type", Value(u"render"));
    passA.set(u"program", Value(u"noop"));
    Object uniformsA;
    uniformsA.set(u"stateSize_id_a@render.pointsEmit", Value(64.0));
    uniformsA.set(u"volumeSize_id_a@synth3d.noise3d", Value(16.0));
    passA.set(u"uniforms", Value(std::move(uniformsA)));
    passA.set(u"inputs", Value(Object{}));
    passA.set(u"outputs", Value(Object{}));

    Object passB;
    passB.set(u"id", Value(u"pass_b"));
    passB.set(u"type", Value(u"render"));
    passB.set(u"program", Value(u"noop"));
    Object uniformsB;
    uniformsB.set(u"stateSize_id_b@render.pointsEmit", Value(128.0));
    passB.set(u"uniforms", Value(std::move(uniformsB)));
    passB.set(u"inputs", Value(Object{}));
    passB.set(u"outputs", Value(Object{}));

    Array passes;
    passes.push_back(Value(std::move(passA)));
    passes.push_back(Value(std::move(passB)));

    Object graph;
    graph.set(u"passes", Value(std::move(passes)));
    graph.set(u"textures", Value(Object{}));
    graph.set(u"programs", Value(Object{}));

    Pipeline pipeline(Value(std::move(graph)), backend, Pipeline::Options{});

    // volumeSize_id_* must clamp to sqrt(maxTextureSize) (RecordingDevice default 8192 -> 64),
    // while an unrelated _id_ uniform stays unclamped.
    pipeline.setUniform(u"volumeSize_id_a@synth3d.noise3d", Value(512.0));
    NM_CHECK(pipeline.globalUniforms().as_object().find(u"volumeSize_id_a@synth3d.noise3d")->as_number() == 64.0);
    pipeline.setUniform(u"otherUniform_id_a@synth3d.noise3d", Value(512.0));
    NM_CHECK(pipeline.globalUniforms().as_object().find(u"otherUniform_id_a@synth3d.noise3d")->as_number() == 512.0);

    // stateSize_id_* must clamp to maxStateSize (default 2048) and must NOT fan out to sibling _id_b.
    pipeline.setUniform(u"stateSize_id_a@render.pointsEmit", Value(8192.0));
    NM_CHECK(pipeline.globalUniforms().as_object().find(u"stateSize_id_a@render.pointsEmit")->as_number() == 2048.0);
    const auto& outPasses = pipeline.graph().as_object().find(u"passes")->as_array();
    NM_CHECK(outPasses[0].as_object().find(u"uniforms")->as_object()
                 .find(u"stateSize_id_a@render.pointsEmit")->as_number() == 2048.0);
    NM_CHECK(outPasses[1].as_object().find(u"uniforms")->as_object()
                 .find(u"stateSize_id_b@render.pointsEmit")->as_number() == 128.0);

    // Unscoped setUniform must fan out to all _id_ variants in passes and globalUniforms.
    pipeline.setUniform(u"stateSize", Value(512.0));
    NM_CHECK(pipeline.globalUniforms().as_object().find(u"stateSize_id_a@render.pointsEmit")->as_number() == 512.0);
    NM_CHECK(pipeline.globalUniforms().as_object().find(u"stateSize_id_b@render.pointsEmit")->as_number() == 512.0);
    NM_CHECK(outPasses[0].as_object().find(u"uniforms")->as_object()
                 .find(u"stateSize_id_a@render.pointsEmit")->as_number() == 512.0);
    NM_CHECK(outPasses[1].as_object().find(u"uniforms")->as_object()
                 .find(u"stateSize_id_b@render.pointsEmit")->as_number() == 512.0);

    // dimensionReferencesScopedParam must match _id_ variants for param and screenDivide,
    // including element identities whose own name contains "_id_".
    Object dimParam;
    dimParam.set(u"param", Value(u"stateSize_id_a@render.pointsEmit"));
    NM_CHECK(Pipeline::dimensionReferencesScopedParam(Value(std::move(dimParam)), u"stateSize"));
    Object dimDiv;
    dimDiv.set(u"screenDivide", Value(u"zoom_id_pond@synth.reactionDiffusion"));
    NM_CHECK(Pipeline::dimensionReferencesScopedParam(Value(std::move(dimDiv)), u"zoom"));
    Object dimEmbedded;
    dimEmbedded.set(u"param", Value(u"stateSize_id_foo_id_bar@render.pointsEmit"));
    NM_CHECK(Pipeline::dimensionReferencesScopedParam(Value(std::move(dimEmbedded)), u"stateSize"));
}

void test_inherits_state_size_runtime_updates() {
    PreserveTrackingDevice device;
    WebGPUBackend backend(device);

    Object emitPass;
    emitPass.set(u"id", Value(u"node_1_pass_0"));
    emitPass.set(u"type", Value(u"render"));
    emitPass.set(u"program", Value(u"noop"));
    emitPass.set(u"stepIndex", Value(1.0));
    emitPass.set(u"effectKey", Value(u"points.emitSt"));
    Object emitUniforms;
    emitUniforms.set(u"stateSize", Value(64.0));
    emitUniforms.set(u"stateSize_node_1", Value(64.0));
    emitPass.set(u"uniforms", Value(std::move(emitUniforms)));
    Object emitScoped;
    emitScoped.set(u"stateSize", Value(u"stateSize_node_1"));
    emitPass.set(u"scopedParams", Value(std::move(emitScoped)));
    emitPass.set(u"inputs", Value(Object{}));
    emitPass.set(u"outputs", Value(Object{}));

    Object behPass;
    behPass.set(u"id", Value(u"node_2_pass_0"));
    behPass.set(u"type", Value(u"render"));
    behPass.set(u"program", Value(u"noop"));
    behPass.set(u"stepIndex", Value(2.0));
    behPass.set(u"effectKey", Value(u"points.behSt"));
    behPass.set(u"inheritsStateSize", Value(true));
    Object behUniforms;
    behUniforms.set(u"stateSize", Value(64.0));
    behUniforms.set(u"stateSize_node_1", Value(64.0));
    behPass.set(u"uniforms", Value(std::move(behUniforms)));
    behPass.set(u"inputs", Value(Object{}));
    behPass.set(u"outputs", Value(Object{}));

    Array passes;
    passes.push_back(Value(std::move(emitPass)));
    passes.push_back(Value(std::move(behPass)));

    Object graph;
    graph.set(u"passes", Value(std::move(passes)));
    graph.set(u"textures", Value(Object{}));
    graph.set(u"programs", Value(Object{}));

    Pipeline pipeline(Value(std::move(graph)), backend, Pipeline::Options{});

    // applyStepParameterValues must NOT let downstream behavior's default 256 clobber emitter's 64,
    // and updating emitter's stateSize to 128 must broadcast to downstream inheritsStateSize pass.
    Object stateSizeSpec;
    stateSizeSpec.set(u"type", Value(u"int"));
    stateSizeSpec.set(u"uniform", Value(u"stateSize"));
    Object globals;
    globals.set(u"stateSize", Value(std::move(stateSizeSpec)));
    Object effectDef;
    effectDef.set(u"globals", Value(std::move(globals)));

    Object stepParams;
    Object step1;
    step1.set(u"stateSize", Value(128.0));
    Object step2;
    step2.set(u"stateSize", Value(256.0));
    stepParams.set(u"step_1", Value(std::move(step1)));
    stepParams.set(u"step_2", Value(std::move(step2)));

    pipeline.applyStepParameterValues(
        Value(std::move(stepParams)),
        [&](const JsString&) { return Value(effectDef); },
        [](const Value& v, const Value&) { return v; });

    const auto& outPasses = pipeline.graph().as_object().find(u"passes")->as_array();
    NM_CHECK(outPasses[0].as_object().find(u"uniforms")->as_object().find(u"stateSize")->as_number() == 128.0);
    NM_CHECK(outPasses[0].as_object().find(u"uniforms")->as_object().find(u"stateSize_node_1")->as_number() == 128.0);
    NM_CHECK(outPasses[1].as_object().find(u"uniforms")->as_object().find(u"stateSize")->as_number() == 128.0);
    NM_CHECK(outPasses[1].as_object().find(u"uniforms")->as_object().find(u"stateSize_node_1")->as_number() == 128.0);
}

}  // namespace

int main() {
    test_recreate_texture_preserving_cleans_up_temp_texture_on_failure();
    test_view_provider_updates();
    test_element_id_scoped_uniforms_and_caps();
    test_inherits_state_size_runtime_updates();
    std::printf("test_pipeline_lifecycle: ok\n");
    return 0;
}
