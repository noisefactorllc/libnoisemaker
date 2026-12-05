#pragma once

// The reference pipeline executor (shaders/src/runtime/pipeline.js, Pipeline)
// over the WebGPU backend. Methods keep the reference's names and its order of
// backend calls; parity/check_pipeline.mjs compares the device calls and the
// pipeline's state with the reference Pipeline on a recording mock device.
//
// Ported so far: the surfaces and textures (init, compilePrograms, resize,
// createSurfaces, recreateTextures with texture pooling, resolveDimension, the
// volume-size clamp and the MRT format budget), the lifecycle-effect
// bookkeeping with synth/media's onUpdate, and the frame (render with its
// global uniforms, automation values, conditions, repeats, viewports, the
// within-frame ping-pong of surfaces, mip regeneration and the swap), and
// the parameter paths (setUniform with palette expansion, scoped variants,
// aliases and texture resizing, and broadcastChainScopedParam), the host's
// MIDI and audio states (automation values, the note grid, the clock, the
// waveform and spectrum) and getAudioInputRequirements. Not ported yet:
// dispose, renderCubemap and preflight.
//
// The graph is the compiler's graph as JSON: passes, programs, textures and
// allocations, with the two Maps as objects (their keys are texture ids, never
// array indices, so the orders agree), and renderSurface.
//
// Outside the port: sinks and presentation (the pipeline here registers no
// CanvasSink); the asyncInit overlays of filter/fibers, filter/scratches and
// filter/strayHair (host inputs, ported with the host's canvas; the reference
// run in Node fails before it draws, so neither side makes a device call);
// effects registered at run time beyond the catalog's (the reference's
// registry takes any, and the hooks here come from the catalog's jsHooks); a
// width or height other than a number; a graph whose passes are not an array
// or whose textures are not an object; texture ids that are array indices
// (they would reorder as object keys); a program id other than a string; a
// surface id that is undefined (a texture spec for a mesh surface no pass
// references); a uniform named __proto__; a global uniform resolution,
// tileOffset or fullResolution that is truthy and not an array or object (the
// reference writes its elements); pass uniforms other than objects where a
// parameter is written into them; the asyncInit regeneration setUniform
// triggers (the overlays are host inputs, above); and a MIDI channel that
// names an Object.prototype member (the reference reads that member).

#include "gpu/backend/automation.h"
#include "gpu/backend/backend.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>

#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace libnoisemaker::backend {

// One record of this.surfaces.
struct Surface {
    // A double-buffered surface: the texture ids it reads and writes. They are
    // undefined (empty) for a mesh surface.
    std::optional<JsString> read;
    std::optional<JsString> write;
    double currentFrame = 0;
    // A mesh surface (mesh0-mesh7): its three data textures and their size.
    bool mesh = false;
    JsString positions;
    JsString normals;
    JsString uvs;
    double width = 0;
    double height = 0;
    // swapBuffers() gives a mesh surface a currentFrame too.
    bool meshCurrentFrame = false;
};

class Pipeline {
public:
    struct Options {
        bool texturePooling = false;
    };

    Pipeline(Value graph, WebGPUBackend& backend, Options options);

    // init(width, height): backend.init(), compilePrograms(), resize().
    void init(double width, double height);
    // compilePrograms(graph): the programs of `graph`, the current graph by
    // default, compiled without touching the graph. A failing program throws
    // after the backend gets back the programs it held before the call
    // (restorePrograms), so a rejected candidate never replaces a program the
    // current graph renders with. The backend holds those accepted programs
    // while candidate programs compile, and the accepted programs the commit
    // replaced release their device objects.
    void compilePrograms(const Value* graph = nullptr);
    void resize(double width, double height);
    // compiler.js swapGraph() in 1.0.351, the steps of recompile() once
    // compileGraphFor() has the new graph: createSurfaces(),
    // recreateTextures(collectDefaultUniforms()), initAsyncEffects() and
    // initLifecycleEffects(), with the accepted graph's textures parked
    // aside while the candidate rebuilds. On a refusal the accepted graph's
    // records are handed back, its surfaces and textures are re-seated, the
    // candidate's allocations are reclaimed and the hooks re-run for the
    // restored graph. Errors propagate; recompile() logs them and returns
    // null. compileGraphFor() compiles the DSL source, which is the core's
    // compile here, outside the pipeline.
    void recompile(Value graph);

    void createSurfaces();
    void recreateTextures(const Value& uniforms);
    void updateParameterTextures(const Value& uniforms);
    void refreshMipTargets();
    Value collectDefaultUniforms() const;
    // collectGraphTextureIds(): the backend texture ids the current graph
    // layout owns, the ones swapGraph() snapshots before a rebuild. Insertion
    // order, which the prune's destroy loop must keep.
    std::vector<JsString> collectGraphTextureIds() const;
    // pruneReplacedResources(previousTextureIds): the swapped-out graph's
    // stale dynamic surfaces, graph textures and alias entries after a
    // successful swap, and the refused candidate's own allocations after a
    // refusal. Runtime-managed textures are never touched.
    void pruneReplacedResources(std::vector<JsString> previousTextureIds);
    // pruneUnreferencedPrograms(graph): the programs no pass of `graph`
    // renders with, released after a successful swap.
    void pruneUnreferencedPrograms(const Value& graph);
    double resolveDimension(const Value& spec, double screenSize, const Value& uniforms, double min = 1.0);
    void initAsyncEffects();
    // _compiledAsyncParams(pass, effectDef): the host's globalUniforms, with
    // each effect global's node-compiled value over the global's default.
    // pass.uniforms holds the node's DSL arguments and globals defaults at
    // compile time, keyed by uniform name; map them to param names.
    // Node-compiled values win over globals: setUniform() keeps both in sync
    // for uniforms the host sets, and a node's own DSL arguments must not be
    // clobbered by an unrelated global. The host draw that runs this at the
    // resize moment reads the globalUniforms as they stand there, before any
    // step values are applied.
    Value compiledAsyncParams(const Value& pass, const Value& effectDef) const;
    void initLifecycleEffects();
    // { pooling, allocations, sharedTextures, textures }
    Value getResourcePlan() const;

    // render(time): one frame at the normalized time. Presentation is outside
    // the port.
    void render(double time);
    void syncTime(double time) { lastTime_ = time; hasTimeReference_ = true; }
    // setTileRegion({ offset, fullResolution, renderScale }) and clearTileRegion().
    void setTileRegion(std::array<double, 2> offset, std::array<double, 2> fullResolution,
                       std::optional<double> renderScale);
    void clearTileRegion();
    void clearSurface(const JsString& name);

    // setUniform(name, value): the global value, and every pass that reads
    // it, its aliases and, for an unscoped name, its chain- and node-scoped
    // variants; textures whose size depends on it are resized. Values are
    // copied: an object value counts as new on each call (the reference
    // compares identity), and no array is shared between the global value
    // and the passes, as the reference shares the one its caller passed.
    void setUniform(const JsString& name, Value value);
    // broadcastChainScopedParam(sourcePass, uniformName, scopedName), with
    // the source pass by its index in graph.passes; an index past the end
    // reads an undefined pass, as the reference does.
    void broadcastChainScopedParam(size_t sourcePass, const JsString& uniformName, const JsString& scopedName);
    // pass.uniforms[name] = value on graph.passes[pass], as the UI parameter
    // paths write a pass's value before they broadcast it.
    void setPassUniform(size_t pass, const JsString& name, Value value);
    // The reference CanvasRenderer's applyStepParameterValues
    // (renderer/canvas.js): { step_N: { param: value } } written into each
    // pass of step N, with getEffect's definition for the pass's effectKey
    // and values converted by convert (convertParameterForUniform); aliases
    // written, chain-scoped variants broadcast, palettes expanded after the
    // step's writes, and textures recreated when a scoped parameter
    // changed. The asyncInit regeneration it asks for is outside the port
    // (the overlays are host inputs). As in setUniform, values are copied:
    // the reference gives a scoped variant the same array as its base
    // uniform, which nothing then changes in place.
    void applyStepParameterValues(const Value& stepParameterValues,
                                  const std::function<Value(const JsString& effectKey)>& getEffect,
                                  const std::function<Value(const Value& value, const Value& spec)>& convert);
    static bool dimensionReferencesParam(const Value& spec, const JsString& paramName);

    // setMidiState and setAudioState: the host's states automation and the
    // frame read, or none. The reference's global audioWaveform and
    // audioSpectrum alias the arrays of the audio state a frame last read,
    // even after it is detached, until setUniform replaces them; the pipeline
    // keeps that state alive and copies its arrays at each frame's start,
    // which is when passes read them (between frames the reference's globals
    // show newer values).
    void setMidiState(std::shared_ptr<const MidiState> midi);
    void setAudioState(std::shared_ptr<const AudioState> audio);
    // Date.now() for MIDI falloff: epoch milliseconds, read once per
    // automation value per pass, as the reference reads it.
    void setWallClock(std::function<double()> clock) { wallClock_ = std::move(clock); }
    // { needsLegacy, needsLegacyRaw, selected: [{ id, name, channel, needsRaw }] }:
    // the audio captures the graph's audio() values and audio effects need.
    Value getAudioInputRequirements() const;
    static bool dimensionReferencesScopedParam(const Value& spec, const JsString& paramName);
    // The frame state, refreshed in place as the reference reuses its object.
    const FrameState& getFrameState();
    // The writes parity/batch-golden.mjs makes for its fresh state:
    // surface.read and surface.write of a surface, and globalUniforms = {},
    // frameIndex = 0 and lastTime = 0.
    void setSurfaceTextures(const JsString& name, JsString read, JsString write);
    void resetFrameState();

    const Value& graph() const { return graph_; }
    double width() const { return width_; }
    double height() const { return height_; }
    const std::vector<std::pair<JsString, Surface>>& surfaces() const { return surfaces_; }
    const std::vector<std::optional<JsString>>& mipTargets() const { return mipTargets_; }
    // this._feedbackSurfaces, unset until createSurfaces() runs.
    const std::optional<std::vector<JsString>>& feedbackSurfaces() const { return feedbackSurfaces_; }
    const std::optional<bool>& needsMidiNoteGrid() const { return needsMidiNoteGrid_; }
    const std::vector<std::pair<JsString, JsString>>& textureAliases() const { return textureAliases_; }
    const std::vector<Value>& diagnostics() const { return diagnostics_; }
    const std::vector<JsString>& lifecycleEffects() const { return lifecycleEffects_; }
    const Value& globalUniforms() const { return globalUniforms_; }
    double frameIndex() const { return frameIndex_; }
    double lastTime() const { return lastTime_; }
    double lastPassCount() const { return lastPassCount_; }
    // this.frameReadTextures and this.frameWriteTextures: surface name to the
    // texture id passes read and write this frame.
    // A Map from surface name to texture id: insertion order, keyed lookup.
    class FrameBindings {
    public:
        const std::optional<JsString>* get(const JsString& name) const;
        void set(const JsString& name, std::optional<JsString> id);
        void clear();
        const std::vector<std::pair<JsString, std::optional<JsString>>>& entries() const { return entries_; }

    private:
        std::vector<std::pair<JsString, std::optional<JsString>>> entries_;
        std::unordered_map<JsString, size_t> index_;
    };
    const FrameBindings& frameReadTextures() const { return frameReadTextures_; }
    const FrameBindings& frameWriteTextures() const { return frameWriteTextures_; }
    // The proxy's uniforms and the object the next resolution fills.
    const Value& proxyUniforms() const { return *oscillatorPassProxy_.as_object().find(u"uniforms"); }
    const Value& resolvedUniforms() const { return resolvedUniforms_; }

private:
    const Value* graphMember(const char16_t* key) const;
    // A graph's passes when the graph and they are truthy; they must be an
    // array. passes() reads this.graph's.
    static const Array* graphPasses(const Value& graph);
    Array* passes();
    const Array* passes() const;
    // resolveProgramSpec(pass, graph): the graph's spec for the pass's
    // program, the current graph by default.
    Value resolveProgramSpec(const Value& pass, const Value* graph) const;
    // The backend gets back the programs in `accepted`, and releases every
    // program compiled since.
    void restorePrograms(std::unordered_map<JsString, ProgramInfo> accepted);
    // this.graph.textures when the graph and it are truthy; it must be an object.
    Object* textures();
    const Object* textures() const;
    Surface* surface(const JsString& name);

    static std::optional<JsString> parseGlobalName(const Value& texId);
    static bool isVolumeSizeUniform(const JsString& name);
    Value clampVolumeSize(const Value& value);
    void clampGraphVolumeSizes();
    void applyMrtFormatBudget();
    void recreateTexturePreserving(const std::optional<JsString>& texId, const Value& spec);
    std::vector<std::pair<JsString, JsString>> buildTexturePoolingPlan() const;
    void releaseRegroupedTextures(const std::vector<std::pair<JsString, JsString>>& previousAliases,
                                  const std::vector<std::pair<JsString, JsString>>& nextAliases);
    void applyTextureAliases();

    void updateGlobalUniforms(double time, double deltaTime);
    void invokeUpdateHooks();
    Value* resolvePassUniforms(Value& pass, double time);
    bool shouldSkipPass(const Value& pass) const;
    double resolveRepeatCount(const Value& pass) const;
    void resolvePassViewport(Value& pass, Value& cacheHolder);
    void adoptIterationBindings(const Value& pass);
    void updateFrameSurfaceBindings(const Value& pass, const FrameState& state);
    void swapBuffers();

    Value graph_;
    WebGPUBackend& backend_;
    bool texturePooling_;
    std::vector<std::pair<JsString, JsString>> textureAliases_;
    std::vector<Value> diagnostics_;
    std::unordered_set<JsString> warnedDimensionFallbacks_;
    std::vector<std::pair<JsString, Surface>> surfaces_;
    std::unordered_map<JsString, size_t> surfaceIndex_;
    std::vector<std::optional<JsString>> mipTargets_;
    double width_ = 0;
    double height_ = 0;
    bool isCompiling_ = false;
    std::optional<std::vector<JsString>> feedbackSurfaces_;
    std::optional<bool> needsMidiNoteGrid_;
    // this._activeSurfaceNames: the surface names the current graph declares.
    // pruneReplacedResources() drops every other dynamic surface after a
    // graph swap.
    std::optional<std::unordered_set<JsString>> activeSurfaceNames_;
    // this._lifecycleEffects (effect keys in insertion order) and
    // this._initLifecycleDone.
    std::vector<JsString> lifecycleEffects_;
    std::unordered_set<JsString> initLifecycleDone_;
    // synth/media's state, which its onInit sets. The reference keeps it on the
    // registry's single effect instance, shared by every pipeline.
    double mediaImageWidth_ = 0;
    double mediaImageHeight_ = 0;

    // The frame.
    Value globalUniforms_ = Value(Object{});
    double frameIndex_ = 0;
    double lastTime_ = 0;
    bool hasTimeReference_ = false;
    double lastPassCount_ = 0;
    FrameBindings frameReadTextures_;
    FrameBindings frameWriteTextures_;
    std::optional<std::array<double, 2>> tileOffset_;
    std::optional<std::array<double, 2>> fullResolution_;
    // this._renderScale: undefined until setTileRegion, null after clearTileRegion.
    std::optional<double> renderScale_;
    // The uniforms onUpdate hooks returned this frame, by effect key.
    std::vector<std::pair<JsString, Value>> runtimeUniforms_;
    // this._frameState, and the version of the global uniforms it holds.
    FrameState frameState_;
    uint64_t globalUniformsVersion_ = 1;
    uint64_t frameStateVersion_ = 0;
    bool hasRuntimeUniforms_ = false;
    // this._oscillatorPassProxy and this._resolvedUniforms: the reused pass a
    // pass with automation renders as, and the object its uniforms resolve
    // into; the two uniforms objects swap each time the proxy is used, and
    // keep the keys earlier passes resolved, as undefined.
    Value oscillatorPassProxy_;
    ExternalState external_;
    std::shared_ptr<const MidiState> midiState_;
    std::shared_ptr<const AudioState> audioState_;
    // The audio state the global waveform and spectrum alias, and whether
    // each still does (setUniform replaces it).
    std::shared_ptr<const AudioState> audioAlias_;
    bool waveformAliased_ = false;
    bool spectrumAliased_ = false;
    std::function<double()> wallClock_;
    Value resolvedUniforms_ = Value(Object{});
};

}  // namespace libnoisemaker::backend
