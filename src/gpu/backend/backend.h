#pragma once

// The reference WebGPU backend (shaders/src/runtime/backends/webgpu.js,
// WebGPUBackend) over a Device: samplers, textures, programs, bind groups and
// the per-frame uniform buffers. Methods keep the reference's names and its
// order of device calls, which parity/check_backend.mjs compares call by call
// with the reference running on a recording mock device.
//
// Outside the port: a program source that is not a string (the compiler never
// makes one; the reference runs part of compileProgram on it before a string
// method throws), which compileProgram refuses before any device call, and
// texture ids and compute entry points other than strings, which the pipeline
// never uses (the reference keys its Maps by the value itself).

#include "gpu/backend/device.h"
#include "gpu/backend/uniforms.h"
#include "gpu/wgsl/wgsl.h"

#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace libnoisemaker::backend {

// A value the reference throws that is not an Error, such as
// `throw { code: 'ERR_TEXTURE_NOT_FOUND', pass, texture }`.
class ThrownValue : public JsError {
public:
    explicit ThrownValue(Value value) : JsError(u"object", u"[object Object]"), value_(std::move(value)) {}
    const Value& value() const { return value_; }

private:
    Value value_;
};

// One record of this.textures. Members the reference leaves undefined are
// empty or false.
struct TextureRecord {
    Handle handle = 0;
    Handle view = 0;
    std::optional<Handle> renderView;
    std::vector<Handle> mipViews;
    Value width;
    Value height;
    Value depth;
    Value format;  // the spec's format, as given
    Value gpuFormat;
    uint32_t usage = 0;
    bool mipmaps = false;
    double mipLevels = 1;
    bool persistent = false;
    bool is3D = false;
    Value filter;
    bool cube = false;
    bool isExternal = false;
    // generateMipmaps' bind group per level, made on first use.
    std::vector<Handle> mipBindGroups;
    // A render-usage cube's per-face per-level views, face * mipLevels + level.
    std::vector<Handle> mipFaceViews;
    // generateSceneSpecularMipmaps' bind group per face level, same key.
    std::vector<Handle> sceneMipBindGroups;
};

// What compileProgram keeps in this.programs.
struct ProgramInfo {
    bool isCompute = false;
    Handle module = 0;
    Handle pipeline = 0;
    // Compute programs.
    JsString entryPoint;
    std::vector<JsString> entryPoints;
    std::vector<std::pair<JsString, Handle>> pipelines;
    wgsl::OrderedMap<JsString, std::vector<double>> entryPointBindings;
    // Render programs.
    Handle vertexModule = 0;
    Handle fragmentModule = 0;
    JsString vertexEntryPoint;
    JsString fragmentEntryPoint;
    size_t fragmentOutputCount = 1;
    Value outputFormat;
    std::vector<std::pair<JsString, Handle>> pipelineCache;
    // Both.
    std::vector<wgsl::Binding> bindings;
    wgsl::OrderedMap<JsString, std::optional<JsString>> samplerTextureNames;
    bool sourceHasBindings = false;
    ProgramUniforms uniforms;
};

// The pipeline's frame state (getFrameState). A surface names the texture id
// of its current read texture, a write surface that of its write texture; the
// graph appears as the one member the backend reads, renderSurface.
struct FrameState {
    double frameIndex = 0;
    double time = 0;
    Value globalUniforms;
    std::vector<std::pair<JsString, JsString>> surfaces;
    std::vector<std::pair<JsString, Value>> writeSurfaces;
    Value renderSurface;
    Value screenWidth;
    Value screenHeight;
};

// readPixels' result: RGBA8 rows, row 0 first.
struct Pixels {
    Value width;
    Value height;
    std::vector<uint8_t> data;
};

class WebGPUBackend {
public:
    explicit WebGPUBackend(Device& device);

    void init();
    static std::optional<JsString> parseGlobalName(const Value& texId);

    void createTexture(const JsString& id, const Value& spec);
    void createTexture3D(const JsString& id, const Value& spec);
    void destroyTexture(const JsString& id);
    // destroyTextureDirect(id): destroyTexture() without the swap's
    // destroy-time parking. The reference's swapGraph() rebinds
    // backend.destroyTexture while a candidate graph rebuilds, so a destroy
    // of an accepted id parks the record aside; the parking's
    // restoreParked() and destroyParked() call the rebound-away original.
    // The hook member is that rebind: the pipeline sets it for the
    // candidate phase and clears it afterwards.
    void destroyTextureDirect(const JsString& id);
    void setDestroyTextureHook(std::function<void(const JsString&)> hook) { destroyTextureHook_ = std::move(hook); }
    // textures.delete(id): drop the id's map entry without destroying the
    // record's device objects, which a live alias entry still owns.
    void dropTextureEntry(const JsString& id);
    // createCubeTexture(id, { size, format = 'rgba8', mipmaps = false, usage }).
    void createCubeTexture(const JsString& id, const Value& spec);
    // generateSceneSpecularMipmaps(id, firstFace = 0, faceCount = 1): box
    // filter the captured environment or probe mip chain over the cube faces
    // [firstFace, firstFace + faceCount) mod 6, or the one 2D chain.
    void generateSceneSpecularMipmaps(const JsString& id, double firstFace = 0, double faceCount = 1);
    void uploadDataTexture(const JsString& id, const std::vector<float>& data, const Value& width, const Value& height);
    // uploadCubeFace(id, face, { width, height, data }) with RGBA8 data.
    void uploadCubeFace(const JsString& id, const Value& face, const Value& width, const Value& height,
                        const std::vector<uint8_t>& data);
    // uploadMeshData(meshId, positions, normals, uvs, width, height, vertexCount):
    // { success: true, vertexCount }, which the canvas renderer passes on.
    Value uploadMeshData(const JsString& meshId, const std::vector<float>& positions, const std::vector<float>& normals,
                         const std::vector<float>& uvs, const Value& width, const Value& height, const Value& vertexCount);
    void copyTexture(const JsString& srcId, const JsString& dstId);
    void copyTextureScaled(const JsString& srcId, const JsString& dstId);
    void generateMipmaps(const std::vector<JsString>& ids);
    void clearTexture(const JsString& id);
    // updateTextureFromSource(id, canvas, { flipY }) for a 2D canvas created
    // with willReadFrequently, whose getImageData rows are rgba: the path
    // that writes CPU pixels. { width, height }, zero for an empty source.
    // rgba holds width * height * 4 bytes, or it throws a RangeError.
    Value updateTextureFromPixels(const JsString& id, double width, double height, const std::vector<uint8_t>& rgba,
                                  bool flipY);
    // readPixels(textureId): the texture's texels as RGBA8, rgba16float and
    // rgba32float converted as round(v * 255) clamped to 0..255.
    Pixels readPixels(const JsString& textureId);
    // this.textures: get, set (texture pooling names one record by several
    // ids) and keys, in a Map's insertion order.
    const TextureRecord* texture(const JsString& id) const;
    std::shared_ptr<TextureRecord> textureRecord(const JsString& id) const;
    void setTexture(const JsString& id, std::shared_ptr<TextureRecord> record);
    const std::vector<JsString>& textureIds() const { return textureOrder_; }
    uint32_t resolveUsage(const Value& usageArray) const;
    const Value& capabilities() const { return capabilities_; }
    static JsString getName() { return u"WebGPU"; }

    // compileProgram(id, spec), spec being the graph's program spec.
    const ProgramInfo& compileProgram(const JsString& id, const Value& spec);
    const ProgramInfo* program(const JsString& id) const;
    // this.programs, copied for the pipeline's compilePrograms before it
    // compiles, and restored by restorePrograms(accepted) when a program
    // fails, so a rejected candidate never replaces a program the current
    // graph renders with. Every entry the restore drops or replaces releases
    // its device objects, the work the reference's releaseProgram does on
    // the WebGL2 backend.
    std::unordered_map<JsString, ProgramInfo> programsSnapshot() const { return programs_; }
    void restorePrograms(std::unordered_map<JsString, ProgramInfo> accepted);
    // backend._retainedPrograms: the programs an in-flight compile still owes
    // its caller, armed by Pipeline::compilePrograms (and, in the reference,
    // by the canvas hot-reload). While the set is armed, compileProgram() does
    // not release the program its write replaces, so a failed candidate hands
    // the accepted programs back live. The window's owner releases the
    // replaced accepted programs on commit.
    void retainPrograms(const std::unordered_map<JsString, ProgramInfo>& accepted);
    bool retentionArmed() const { return retentionArmed_; }
    void clearRetainedPrograms() {
        retentionArmed_ = false;
        retainedPrograms_.clear();
    }
    // releaseProgram(program): the reference WebGL2 backend deletes the
    // program's uniform block buffers and handle, idempotently. The port's
    // programs hold shader-module and pipeline handles, so those are what a
    // release frees: each owned handle once, never the default vertex module,
    // which the backend's cache owns.
    void releaseProgram(const ProgramInfo& program);
    // programs.delete(id): drop the entry whose device objects the caller
    // releases first (pruneUnreferencedPrograms).
    void dropProgram(const JsString& id);
    // The commit half of the reference Pipeline's compilePrograms: every
    // accepted program the compile replaced has stopped being live, so its
    // device objects go. An entry the live map still holds (its id left the
    // graph, or the compile kept it) stays.
    void releaseReplacedPrograms(const std::unordered_map<JsString, ProgramInfo>& accepted);

    void beginFrame();
    void endFrame();
    // executePass(pass, state): the pass's render or compute pass on the
    // frame's command encoder.
    void executePass(const Value& pass, const FrameState& state);
    // createBindGroup(pass, program, state, pipeline)
    Handle createBindGroup(const Value& pass, const ProgramInfo& program, const FrameState& state,
                           std::optional<Handle> pipeline = std::nullopt);

private:
    Value resolveFormat(const Value& format) const;
    std::optional<BlendState> resolveBlendState(const Value& blend) const;
    Handle defaultVertexModule();
    const ProgramInfo& compileComputeProgram(const JsString& id, const JsString& source, const Value& spec);
    const ProgramInfo& compileRenderProgram(const JsString& id, const JsString& source, const Value& spec);
    std::function<void(const JsString&)> destroyTextureHook_;

    const TextureRecord* textureFor(const Value& texId) const;
    const TextureRecord* textureOrUnscoped(const Value& texId) const;
    std::optional<Handle> uniformBuffer(const Value& pass, const FrameState& state, const ProgramUniforms* program);
    struct Buffer {
        Handle handle = 0;
        double size = 0;
    };
    std::optional<Buffer> singleUniformBuffer(const Value& value, const JsString& typeDecl);
    Buffer bufferFor(double size);
    Handle storageBuffer(const wgsl::Binding& binding, const FrameState& state);
    std::optional<Handle> storageTextureView(const wgsl::Binding& binding, const Value& pass, const FrameState& state);
    std::optional<Handle> outputStorageView(const FrameState& state);
    Handle legacyBindGroup(const Value& pass, const ProgramInfo& program, const FrameState& state);
    Handle createBindGroupFromEntries(Handle layout, const std::vector<BindGroupEntry>& entries);
    std::shared_ptr<TextureRecord> ownRecord(TextureRecord record);

    struct Viewport {
        Value x, y, w, h;
    };
    void executeRenderPass(const Value& pass, ProgramInfo& program, const FrameState& state);
    void executeMRTRenderPass(const Value& pass, ProgramInfo& program, const FrameState& state,
                              const std::vector<JsString>& outputKeys);
    void executeComputePass(const Value& pass, ProgramInfo& program, const FrameState& state);
    Handle resolveRenderPipeline(ProgramInfo& program, const Value& blend, const JsString& topology, const Value& format);
    Handle resolveMRTRenderPipeline(ProgramInfo& program, const Value& blend, const JsString& topology,
                                    const std::vector<Value>& formats);
    Handle resolve3DRenderPipeline(ProgramInfo& program, const Value& blend, const Value& format);
    Handle renderPipeline(ProgramInfo& program, const JsString& key, RenderPipelineDescriptor descriptor);
    Handle getDepthTexture(const Value& width, const Value& height);
    std::optional<Viewport> resolveViewport(const Value& pass, const TextureRecord* tex) const;
    Value resolvePointCount(const Value& pass, const FrameState& state, const Value& outputId, const TextureRecord* outputTex) const;
    Value resolveMeshVertexCount(const Value& pass, const FrameState& state, const TextureRecord* outputTex) const;
    Handle getComputePipeline(ProgramInfo& program, const Value& entryPoint);
    const TextureRecord* resolveComputeTargetTexture(const Value& pass, const FrameState& state) const;
    std::vector<Value> resolveWorkgroups(const Value& pass, const FrameState& state) const;
    void copyBufferToTexture(const FrameState& state, const Value& outputId, const JsString& bufferName);
    Handle getBufferToTextureRenderPipeline(const Value& format);
    Handle getResamplePipeline(const Value& gpuFormat, const JsString& entryPoint);
    void writeTextureRows(Handle texture, const std::vector<float>& data, const Value& width, const Value& height,
                          double bytesPerPixel);
    Handle encoder() const;
    void drawPass(Handle passEncoder, const Value& pass, const FrameState& state, const Value& outputId, const TextureRecord* tex);
    Handle sampler(const Value& type) const;
    const TextureRecord* surfaceTexture(const FrameState& state, const JsString& name) const;
    // this.programs.set(id, programInfo), then releaseProgram(previous)
    // unless the retention window holds it. Fresh handles always differ from
    // the entry they replace.
    void finishProgram(const JsString& id, ProgramInfo info);
    bool isRetained(const ProgramInfo& program) const;

    Device& device_;
    // Records' deleters release through this while the backend lives; a
    // record that outlives the backend leaves its objects to the device.
    std::shared_ptr<Device*> releaser_;
    Value capabilities_;
    std::unordered_map<JsString, std::shared_ptr<TextureRecord>> textures_;
    std::vector<JsString> textureOrder_;
    std::unordered_map<JsString, ProgramInfo> programs_;
    std::vector<std::pair<JsString, Handle>> samplers_;
    Handle dummyTextureView_ = 0;
    Handle defaultVertexModule_ = 0;
    Handle commandEncoder_ = 0;
    std::vector<Buffer> uniformBufferPool_;
    std::vector<Buffer> activeUniformBuffers_;
    std::unordered_map<JsString, Buffer> storageBuffers_;
    std::vector<Buffer> retiredStorageBuffers_;
    std::unordered_map<JsString, Handle> fallbackStorageViews_;
    std::vector<std::shared_ptr<TextureRecord>> depthTextures_;
    std::vector<std::shared_ptr<TextureRecord>> retiredDepthTextures_;
    std::vector<std::pair<JsString, Handle>> bufferToTexturePipelines_;
    Handle resampleModule_ = 0;
    std::vector<std::pair<JsString, Handle>> resamplePipelines_;
    UniformPacker packer_;
    // The armed retention window (backend._retainedPrograms): each retained
    // program's handles stand in for the reference's Set of program objects.
    bool retentionArmed_ = false;
    std::vector<std::vector<Handle>> retainedPrograms_;
};

}  // namespace libnoisemaker::backend
