#include "check.h"
#include "core/edit/jsv.h"
#include "gpu/backend/backend.h"
#include "gpu/backend/pipeline.h"
#include "gpu/backend/recording_device.h"

#include <array>
#include <cstdio>
#include <vector>

namespace {

using libnoisemaker::Array;
using libnoisemaker::JsError;
using libnoisemaker::JsString;
using libnoisemaker::backend::Handle;
using libnoisemaker::backend::Pipeline;
using libnoisemaker::backend::RecordingDevice;
using libnoisemaker::backend::WebGPUBackend;
using libnoisemaker::Object;
using libnoisemaker::Value;
namespace jsv = libnoisemaker::jsv;

// The first failAfter_ modules compile; later ones report a diagnostic, so
// each failure point in compileProgram is reachable one case at a time. The
// device records every module it creates and every release, which the base
// class does not log.
class DiagnosticDevice final : public RecordingDevice {
public:
    void failAfter(size_t calls) { failAfter_ = calls; }

    Handle createShaderModule(const JsString& code) override {
        created_.push_back(RecordingDevice::createShaderModule(code));
        failing_ = created_.size() > failAfter_;
        return created_.back();
    }

    std::vector<JsString> compilationErrors(Handle) override {
        if (failing_) return {u"boom"};
        return {};
    }

    void release(Handle object) noexcept override {
        try {
            released_.push_back(object);
        } catch (...) {
            // Out of memory: the gate only loses this release's check.
        }
        RecordingDevice::release(object);
    }

    std::vector<Handle> created_;
    std::vector<Handle> released_;

private:
    size_t failAfter_ = 0;
    bool failing_ = false;
};

bool released_a(const DiagnosticDevice& device, Handle handle) {
    for (size_t i = 0; i < device.released_.size(); ++i) {
        if (device.released_[i] == handle) return true;
    }
    return false;
}

const char16_t* kFragment = u"@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(0.0); }";
const char16_t* kVertex = u"@vertex fn vs() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }";
const char16_t* kCompute = u"@compute @workgroup_size(1) fn main() {}";

// A failing compute module is released when compileProgram throws.
void test_releases_a_failed_compute_module() {
    DiagnosticDevice device;
    device.failAfter(0);
    WebGPUBackend backend(device);
    backend.init();
    Object spec;
    spec.set(u"wgsl", Value(JsString(kCompute)));
    bool threw = false;
    try {
        backend.compileProgram(u"p", Value(std::move(spec)));
    } catch (const JsError& error) {
        threw = error.name() == JsString(u"ShaderDiagnostic") && error.message() == JsString(u"boom");
    }
    NM_CHECK(threw);
    NM_CHECK(device.created_.size() == 1);
    NM_CHECK(device.released_.size() == 1);
    NM_CHECK(device.released_[0] == device.created_[0]);
}

// A failing render module is released when compileProgram throws.
void test_releases_a_failed_render_module() {
    DiagnosticDevice device;
    device.failAfter(0);
    WebGPUBackend backend(device);
    backend.init();
    Object spec;
    spec.set(u"wgsl", Value(JsString(kFragment)));
    bool threw = false;
    try {
        backend.compileProgram(u"p", Value(std::move(spec)));
    } catch (const JsError& error) {
        threw = error.name() == JsString(u"ShaderDiagnostic") && error.message() == JsString(u"boom");
    }
    NM_CHECK(threw);
    NM_CHECK(device.created_.size() == 1);
    NM_CHECK(device.released_.size() == 1);
    NM_CHECK(device.released_[0] == device.created_[0]);
}

// A failing vertex module is released with the main module it left behind.
void test_releases_a_failed_vertex_module() {
    DiagnosticDevice device;
    device.failAfter(1);
    WebGPUBackend backend(device);
    backend.init();
    Object spec;
    spec.set(u"wgsl", Value(JsString(kFragment)));
    spec.set(u"vertexWGSL", Value(JsString(kVertex)));
    bool threw = false;
    try {
        backend.compileProgram(u"p", Value(std::move(spec)));
    } catch (const JsError& error) {
        threw = error.name() == JsString(u"ShaderDiagnostic") && error.message() == JsString(u"boom");
    }
    NM_CHECK(threw);
    NM_CHECK(device.created_.size() == 2);
    NM_CHECK(device.released_.size() == 2);
    NM_CHECK(released_a(device, device.created_[0]));
    NM_CHECK(released_a(device, device.created_[1]));
}

// A compiling program releases nothing.
void test_releases_nothing_on_success() {
    DiagnosticDevice device;
    device.failAfter(64);
    WebGPUBackend backend(device);
    backend.init();
    Object spec;
    spec.set(u"wgsl", Value(JsString(kFragment)));
    spec.set(u"vertexWGSL", Value(JsString(kVertex)));
    backend.compileProgram(u"p", Value(std::move(spec)));
    NM_CHECK(device.created_.size() == 2);
    NM_CHECK(device.released_.size() == 0);
}

void test_mrt_pipeline_is_built_for_its_actual_attachments() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    Object spec;
    spec.set(u"wgsl", Value(uR"(
        struct Result {
            @location(0) first: vec4f,
            // } @location(2) is not a field.
            @location(1) second: vec4f,
        }
        @fragment fn main(@location(0) uv: vec2f) -> Result {
            return Result(vec4f(uv, 0.0, 1.0), vec4f(1.0));
        }
    )"));
    backend.compileProgram(u"mrt", Value(std::move(spec)));
    const auto log = device.takeLog();
    size_t eagerPipelines = 0;
    for (const auto& call : log) {
        if (libnoisemaker::jsv::strict_equals(libnoisemaker::jsv::get(call, u"call"), Value(u"createRenderPipeline"))) {
            ++eagerPipelines;
        }
    }
    NM_CHECK(eagerPipelines == 0);
    NM_CHECK(backend.programsSnapshot().at(u"mrt").fragmentOutputCount == 2);
}

void test_depth_eviction_waits_for_the_current_frame() {
    using libnoisemaker::backend::FrameState;
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    Object shader;
    shader.set(u"wgsl", Value(kFragment));
    backend.compileProgram(u"mesh", Value(std::move(shader)));
    backend.beginFrame();
    for (int width = 1; width <= 5; ++width) {
        Object spec;
        spec.set(u"width", Value(double(width)));
        spec.set(u"height", Value(1.0));
        const JsString id(1, static_cast<char16_t>(u'a' + width));
        backend.createTexture(id, Value(std::move(spec)));
        Object outputs;
        outputs.set(u"color", Value(id));
        Object pass;
        pass.set(u"program", Value(u"mesh"));
        pass.set(u"drawMode", Value(u"triangles"));
        pass.set(u"outputs", Value(std::move(outputs)));
        backend.executePass(Value(std::move(pass)), FrameState{});
    }
    for (const auto& call : device.takeLog()) {
        NM_CHECK(!libnoisemaker::jsv::strict_equals(libnoisemaker::jsv::get(call, u"call"), Value(u"destroyTexture")));
    }
    backend.endFrame();
    size_t destroyed = 0;
    for (const auto& call : device.takeLog()) {
        if (libnoisemaker::jsv::strict_equals(libnoisemaker::jsv::get(call, u"call"), Value(u"destroyTexture"))) ++destroyed;
    }
    NM_CHECK(destroyed == 1);
}

// A compile that replaces a program releases the program it replaced, each
// owned handle once, as the reference's compileProgram overwrite does.
void test_overwrite_releases_the_replaced_program() {
    DiagnosticDevice device;
    device.failAfter(64);
    WebGPUBackend backend(device);
    backend.init();
    Object spec;
    spec.set(u"wgsl", Value(JsString(kFragment)));
    backend.compileProgram(u"p", Value(std::move(spec)));
    const auto first = backend.programsSnapshot().at(u"p");
    Object replacement;
    replacement.set(u"wgsl", Value(JsString(kCompute)));
    backend.compileProgram(u"p", Value(std::move(replacement)));
    NM_CHECK(device.released_.size() == 2);
    NM_CHECK(released_a(device, first.module));
    NM_CHECK(released_a(device, first.pipeline));
}

// While the retention window is armed, the overwrite keeps the program it
// replaces; the window's owner releases the replaced accepted program on
// commit.
void test_a_retained_program_survives_the_overwrite_until_the_commit() {
    DiagnosticDevice device;
    device.failAfter(64);
    WebGPUBackend backend(device);
    backend.init();
    Object spec;
    spec.set(u"wgsl", Value(JsString(kFragment)));
    backend.compileProgram(u"p", Value(std::move(spec)));
    const auto accepted = backend.programsSnapshot();
    const Handle firstModule = accepted.at(u"p").module;
    backend.retainPrograms(accepted);
    Object replacement;
    replacement.set(u"wgsl", Value(JsString(kCompute)));
    backend.compileProgram(u"p", Value(std::move(replacement)));
    NM_CHECK(device.released_.size() == 0);
    backend.releaseReplacedPrograms(accepted);
    NM_CHECK(device.released_.size() == 2);
    NM_CHECK(released_a(device, firstModule));
    backend.clearRetainedPrograms();
}

// releaseProgram skips the default vertex module, which the backend's cache
// owns, and releases each owned handle once.
void test_release_program_keeps_the_default_vertex_module() {
    DiagnosticDevice device;
    device.failAfter(64);
    WebGPUBackend backend(device);
    backend.init();
    Object spec;
    spec.set(u"wgsl", Value(JsString(kFragment)));
    backend.compileProgram(u"p", Value(std::move(spec)));
    const auto info = backend.programsSnapshot().at(u"p");
    backend.releaseProgram(info);
    NM_CHECK(device.released_.size() == 2);
    NM_CHECK(released_a(device, info.module));
    NM_CHECK(!released_a(device, info.vertexModule));
}

// The pipeline's compilePrograms hands the accepted programs back when a
// candidate fails, and releases the accepted programs the commit replaced.
void test_compile_programs_preserves_accepted_programs_on_rollback_and_releases_them_on_commit() {
    DiagnosticDevice device;
    device.failAfter(64);
    WebGPUBackend backend(device);
    backend.init();
    Object pass;
    pass.set(u"program", Value(u"p"));
    Array passes{Value(std::move(pass))};
    Object spec;
    spec.set(u"wgsl", Value(JsString(kFragment)));
    Object programs;
    programs.set(u"p", Value(std::move(spec)));
    Object graph;
    graph.set(u"passes", Value(std::move(passes)));
    graph.set(u"programs", Value(std::move(programs)));

    Pipeline pipeline(Value(graph), backend, Pipeline::Options{});
    pipeline.compilePrograms();
    const auto accepted = backend.programsSnapshot();
    const Handle firstModule = accepted.at(u"p").module;

    // A failing candidate rolls back: the accepted program stays live.
    device.failAfter(device.created_.size());
    bool threw = false;
    try {
        pipeline.compilePrograms();
    } catch (const JsError& error) {
        threw = error.name() == JsString(u"ShaderDiagnostic");
    }
    NM_CHECK(threw);
    NM_CHECK(!released_a(device, firstModule));
    NM_CHECK(backend.programsSnapshot().at(u"p").module == firstModule);

    // A succeeding candidate commits: the accepted program it replaced
    // releases its device objects.
    device.failAfter(64);
    pipeline.compilePrograms();
    NM_CHECK(released_a(device, firstModule));
}

// swapGraph() reclaims the programs, graph textures and surface textures the
// swapped-in graph drops, and the counts stay bounded across repeated swaps.
void test_swap_graph_reclaims_the_resources_the_new_graph_drops() {
    DiagnosticDevice device;
    device.failAfter(64);
    WebGPUBackend backend(device);
    backend.init();
    const auto texSpec = [] {
        Object spec;
        spec.set(u"width", Value(8.0));
        spec.set(u"height", Value(8.0));
        spec.set(u"format", Value(u"rgba16f"));
        return Value(std::move(spec));
    };
    // graphA: passes a0(prog_a)/a1(prog_b), globals gA and texA.
    // graphB: passes b0(prog_c)/b1(prog_b), globals gB and texB. prog_b
    // renders with both graphs, prog_a only with A, prog_c only with B.
    const auto graph = [&](const char16_t* pass0, const char16_t* prog0, const char16_t* pass1,
                           const char16_t* prog1, const char16_t* texId, const char16_t* globalId) {
        Object in0, out0, passA;
        in0.set(u"src", Value(globalId));
        out0.set(u"color", Value(texId));
        passA.set(u"id", Value(pass0));
        passA.set(u"program", Value(prog0));
        passA.set(u"inputs", Value(std::move(in0)));
        passA.set(u"outputs", Value(std::move(out0)));
        Object in1, out1, passB;
        in1.set(u"src", Value(texId));
        out1.set(u"color", Value(u"o0"));
        passB.set(u"id", Value(pass1));
        passB.set(u"program", Value(prog1));
        passB.set(u"inputs", Value(std::move(in1)));
        passB.set(u"outputs", Value(std::move(out1)));
        Object fragment, programs, textures;
        fragment.set(u"wgsl", Value(JsString(kFragment)));
        programs.set(prog0, Value(fragment));
        programs.set(prog1, Value(fragment));
        textures.set(texId, texSpec());
        textures.set(globalId, texSpec());
        Object built;
        built.set(u"passes", Value(Array{std::move(passA), std::move(passB)}));
        built.set(u"programs", Value(std::move(programs)));
        built.set(u"textures", Value(std::move(textures)));
        return Value(std::move(built));
    };

    const Value graphA = graph(u"a0", u"prog_a", u"a1", u"prog_b", u"texA", u"global_gA");
    const Value graphB = graph(u"b0", u"prog_c", u"b1", u"prog_b", u"texB", u"global_gB");

    Pipeline pipeline(Value(graphA), backend, Pipeline::Options{});
    pipeline.init(8.0, 8.0);
    NM_CHECK(backend.programsSnapshot().count(u"prog_a") == 1);
    NM_CHECK(backend.textureRecord(u"texA") != nullptr);
    const Handle texAView = backend.textureRecord(u"texA")->view;
    const Handle progAModule = backend.programsSnapshot().at(u"prog_a").module;

    // The real compile path runs the new graph's programs before the swap
    // hands over.
    pipeline.compilePrograms(&graphB);
    pipeline.recompile(graphB);

    NM_CHECK(!backend.programsSnapshot().count(u"prog_a"));
    NM_CHECK(backend.programsSnapshot().count(u"prog_b") == 1);
    NM_CHECK(backend.programsSnapshot().count(u"prog_c") == 1);
    NM_CHECK(backend.textureRecord(u"texA") == nullptr);
    NM_CHECK(backend.textureRecord(u"global_gA_read") == nullptr);
    NM_CHECK(backend.textureRecord(u"global_gA_write") == nullptr);
    NM_CHECK(backend.textureRecord(u"texB") != nullptr);
    NM_CHECK(released_a(device, texAView));
    NM_CHECK(released_a(device, progAModule));
    bool sawGA = false, sawGB = false;
    for (const auto& entry : pipeline.surfaces()) {
        sawGA = sawGA || entry.first == JsString(u"gA");
        sawGB = sawGB || entry.first == JsString(u"gB");
    }
    NM_CHECK(!sawGA && sawGB);

    // Swapping back and forth stays bounded: the same resources are reclaimed
    // each time and no count grows.
    for (int i = 0; i < 3; ++i) {
        pipeline.compilePrograms(&graphA);
        pipeline.recompile(graphA);
        pipeline.compilePrograms(&graphB);
        pipeline.recompile(graphB);
    }
    NM_CHECK(backend.programsSnapshot().size() == 2);
    NM_CHECK(backend.textureRecord(u"texA") == nullptr);
    NM_CHECK(backend.textureRecord(u"texB") != nullptr);
}

// A refused swap leaves the previously accepted graph installed and touches
// no resource: no texture is created or destroyed and no program is added or
// released.
void test_a_refused_swap_preserves_the_accepted_graph() {
    DiagnosticDevice device;
    device.failAfter(64);
    WebGPUBackend backend(device);
    backend.init();
    Object pass;
    pass.set(u"program", Value(u"prog_a"));
    Object outputs;
    outputs.set(u"color", Value(u"texA"));
    pass.set(u"outputs", Value(std::move(outputs)));
    Object spec;
    spec.set(u"wgsl", Value(JsString(kFragment)));
    Object programs;
    programs.set(u"prog_a", Value(std::move(spec)));
    Object textures;
    Object texSpec;
    texSpec.set(u"width", Value(8.0));
    texSpec.set(u"height", Value(8.0));
    texSpec.set(u"format", Value(u"rgba16f"));
    textures.set(u"texA", Value(std::move(texSpec)));
    Object graphA;
    graphA.set(u"passes", Value(Array{Value(std::move(pass))}));
    graphA.set(u"programs", Value(std::move(programs)));
    graphA.set(u"textures", Value(std::move(textures)));

    Pipeline pipeline(Value(graphA), backend, Pipeline::Options{});
    pipeline.init(8.0, 8.0);
    const auto programsBefore = backend.programsSnapshot();
    const Handle texAView = backend.textureRecord(u"texA")->view;
    device.takeLog();  // clear init's calls

    // A null pass refuses the swap at createSurfaces' first scan, before any
    // resource is touched. The refused graph is a fresh object: a copied
    // graph's object is shared, and a write through it would touch the live
    // graph.
    Object refusedObject;
    refusedObject.set(u"passes", Value(Array{Value()}));
    refusedObject.set(u"programs", jsv::member(graphA, u"programs"));
    refusedObject.set(u"textures", jsv::member(graphA, u"textures"));
    const Value refused(std::move(refusedObject));
    bool threw = false;
    try {
        pipeline.recompile(refused);
    } catch (const JsError&) {
        threw = true;
    }
    NM_CHECK(threw);
    // The accepted graph stays installed: its pass object is back in place
    // (the refused candidate's only pass is undefined).
    NM_CHECK(pipeline.graph().as_object().find(u"passes")->as_array()[0].is_object());
    NM_CHECK(device.takeLog().empty());
    const auto programsAfter = backend.programsSnapshot();
    NM_CHECK(programsAfter.size() == programsBefore.size());
    NM_CHECK(programsAfter.at(u"prog_a").module == programsBefore.at(u"prog_a").module);
    NM_CHECK(backend.textureRecord(u"texA") != nullptr);
    NM_CHECK(!released_a(device, texAView));
}

// The sync range gives createCubeTexture a mipmaps option and, with the
// render usage, one 2D view per face level (face * mipLevels + level).
void test_cube_mipmaps_create_the_face_views() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    device.takeLog();  // clear init's calls
    Object spec;
    spec.set(u"size", Value(16.0));
    spec.set(u"mipmaps", Value(true));
    spec.set(u"usage", Value(Array{Value(u"render")}));
    backend.createCubeTexture(u"cube", Value(std::move(spec)));
    const auto log = device.takeLog();
    NM_CHECK(log.size() == 32);  // createTexture + the cube view + 6 * 5 face views
    const auto& created = log[0];
    NM_CHECK(jsv::strict_equals(jsv::get(created, u"call"), Value(u"createTexture")));
    const auto size = jsv::iterate(jsv::get(created, u"size"), u"size");
    NM_CHECK(size.size() == 3 && jsv::strict_equals(size[0], Value(16.0)) &&
             jsv::strict_equals(size[1], Value(16.0)) && jsv::strict_equals(size[2], Value(6.0)));
    NM_CHECK(jsv::strict_equals(jsv::get(created, u"mipLevelCount"), Value(5.0)));
    NM_CHECK(jsv::strict_equals(jsv::get(created, u"format"), Value(u"rgba8unorm")));
    NM_CHECK(jsv::strict_equals(jsv::get(created, u"usage"), Value(22.0)));  // TEXTURE_BINDING | COPY_DST | RENDER_ATTACHMENT
    NM_CHECK(jsv::strict_equals(jsv::get(log[1], u"dimension"), Value(u"cube")));
    const auto& faceView = log[2 + 5 + 1];  // face 1, level 1: createTexture + cube view come first
    NM_CHECK(jsv::strict_equals(jsv::get(faceView, u"call"), Value(u"createView")));
    NM_CHECK(jsv::strict_equals(jsv::get(faceView, u"dimension"), Value(u"2d")));
    NM_CHECK(jsv::strict_equals(jsv::get(faceView, u"baseArrayLayer"), Value(1.0)));
    NM_CHECK(jsv::strict_equals(jsv::get(faceView, u"baseMipLevel"), Value(1.0)));
    NM_CHECK(jsv::strict_equals(jsv::get(faceView, u"arrayLayerCount"), Value(1.0)));
    NM_CHECK(jsv::strict_equals(jsv::get(faceView, u"mipLevelCount"), Value(1.0)));
    const auto* record = backend.texture(u"cube");
    NM_CHECK(record && record->mipmaps && record->cube && record->mipLevels == 5);
    NM_CHECK(jsv::strict_equals(record->gpuFormat, Value(u"rgba8unorm")));
    NM_CHECK(jsv::strict_equals(record->format, Value(u"rgba8")));
}

// generateSceneSpecularMipmaps box filters each face's mip chain with the
// fsBoxMip fragment, one cached bind group per face level, and submits an
// encoder it owns. A second face reuses the pipeline but builds its own bind
// groups; the same face reuses its cached bind groups.
void test_generate_scene_specular_mipmaps_filters_the_capture_per_face_level() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    device.takeLog();  // clear init's calls
    Object spec;
    spec.set(u"size", Value(16.0));
    spec.set(u"mipmaps", Value(true));
    spec.set(u"usage", Value(Array{Value(u"render")}));
    backend.createCubeTexture(u"cube", Value(std::move(spec)));
    std::vector<Value> viewIds;  // [0] the cube view, then the 30 face views
    for (const auto& call : device.takeLog()) {
        if (jsv::strict_equals(jsv::get(call, u"call"), Value(u"createView"))) viewIds.push_back(jsv::get(call, u"id"));
    }
    backend.generateSceneSpecularMipmaps(u"cube", 0, 1);
    const auto log = device.takeLog();
    size_t modules = 0, pipelines = 0, groups = 0, passes = 0, viewports = 0, submits = 0, groupIndex = 0;
    for (const auto& call : log) {
        const Value kind = jsv::get(call, u"call");
        if (jsv::strict_equals(kind, Value(u"createShaderModule"))) {
            ++modules;
            // The locked resample source plus the appended fsBoxMip fragment.
            const JsString code = jsv::to_string(jsv::get(call, u"code"));
            NM_CHECK(code.find(u"fn fsBoxMip") != JsString::npos && code.find(u"fn vs") != JsString::npos);
        } else if (jsv::strict_equals(kind, Value(u"createRenderPipeline"))) {
            ++pipelines;
            NM_CHECK(jsv::strict_equals(jsv::get(jsv::get(call, u"fragment"), u"entryPoint"), Value(u"fsBoxMip")));
            NM_CHECK(jsv::strict_equals(jsv::get(jsv::get(call, u"vertex"), u"entryPoint"), Value(u"vs")));
        } else if (jsv::strict_equals(kind, Value(u"getBindGroupLayout"))) {
            ++groupIndex;
        } else if (jsv::strict_equals(kind, Value(u"createBindGroup"))) {
            ++groups;
            const auto entries = jsv::iterate(jsv::get(call, u"entries"), u"entries");
            NM_CHECK(entries.size() == 1);
            NM_CHECK(jsv::strict_equals(jsv::get(entries[0], u"binding"), Value(0.0)));
            // Face 0, level k + 1 reads the face view one level below it.
            NM_CHECK(jsv::strict_equals(jsv::get(entries[0], u"view"), viewIds[groupIndex]));
        } else if (jsv::strict_equals(kind, Value(u"beginRenderPass"))) {
            ++passes;
            const auto colors = jsv::iterate(jsv::get(call, u"colorAttachments"), u"colorAttachments");
            NM_CHECK(colors.size() == 1);
            NM_CHECK(jsv::strict_equals(jsv::get(colors[0], u"view"), viewIds[groupIndex + 1]));
            NM_CHECK(jsv::strict_equals(jsv::get(colors[0], u"loadOp"), Value(u"clear")));
        } else if (jsv::strict_equals(kind, Value(u"setViewport"))) {
            ++viewports;
        } else if (jsv::strict_equals(kind, Value(u"submit"))) {
            ++submits;
        }
    }
    NM_CHECK(modules == 1 && pipelines == 1);
    NM_CHECK(groupIndex == 4 && groups == 4 && passes == 4);
    NM_CHECK(viewports == 0);  // the reference sets no viewport on this path
    NM_CHECK(submits == 1);    // no frame is open, so the call owns the encoder

    // Face 1 reuses the pipeline and builds its own bind groups.
    backend.generateSceneSpecularMipmaps(u"cube", 1, 1);
    size_t secondModules = 0, secondPipelines = 0, secondGroups = 0, secondPasses = 0;
    size_t secondIndex = 0;
    for (const auto& call : device.takeLog()) {
        const Value kind = jsv::get(call, u"call");
        if (jsv::strict_equals(kind, Value(u"createShaderModule"))) ++secondModules;
        else if (jsv::strict_equals(kind, Value(u"createRenderPipeline"))) ++secondPipelines;
        else if (jsv::strict_equals(kind, Value(u"getBindGroupLayout"))) ++secondIndex;
        else if (jsv::strict_equals(kind, Value(u"createBindGroup"))) {
            ++secondGroups;
            const auto entries = jsv::iterate(jsv::get(call, u"entries"), u"entries");
            // Face 1, level secondIndex reads the face view one level below.
            NM_CHECK(jsv::strict_equals(jsv::get(entries[0], u"view"), viewIds[1 + 5 + secondIndex - 1]));
        } else if (jsv::strict_equals(kind, Value(u"beginRenderPass"))) {
            ++secondPasses;
        }
    }
    NM_CHECK(secondModules == 0 && secondPipelines == 0);
    NM_CHECK(secondIndex == 4 && secondGroups == 4 && secondPasses == 4);

    // The same face reuses its cached bind groups.
    backend.generateSceneSpecularMipmaps(u"cube", 0, 1);
    size_t thirdGroups = 0, thirdPasses = 0;
    for (const auto& call : device.takeLog()) {
        const Value kind = jsv::get(call, u"call");
        if (jsv::strict_equals(kind, Value(u"createBindGroup"))) ++thirdGroups;
        else if (jsv::strict_equals(kind, Value(u"beginRenderPass"))) ++thirdPasses;
    }
    NM_CHECK(thirdGroups == 0 && thirdPasses == 4);
}

// A plain cube skips the specular path; a 2D mip chain filters through its
// mipViews with face 0.
void test_generate_scene_specular_mipmaps_skips_a_plain_cube_and_filters_a_2d_chain() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    device.takeLog();  // clear init's calls
    Object plain;
    plain.set(u"size", Value(8.0));
    backend.createCubeTexture(u"plain", Value(std::move(plain)));
    NM_CHECK(!backend.texture(u"plain")->mipmaps);
    device.takeLog();
    backend.generateSceneSpecularMipmaps(u"plain", 0, 1);
    NM_CHECK(device.takeLog().empty());

    Object tspec;
    tspec.set(u"width", Value(8.0));
    tspec.set(u"height", Value(8.0));
    tspec.set(u"mipmaps", Value(true));
    backend.createTexture(u"env", Value(std::move(tspec)));
    std::vector<Value> viewIds;  // [0] the texture view, then 4 mip views
    for (const auto& call : device.takeLog()) {
        if (jsv::strict_equals(jsv::get(call, u"call"), Value(u"createView"))) viewIds.push_back(jsv::get(call, u"id"));
    }
    backend.generateSceneSpecularMipmaps(u"env", 0, 1);
    const auto log = device.takeLog();
    size_t passes = 0, groups = 0, groupIndex = 0;
    for (const auto& call : log) {
        const Value kind = jsv::get(call, u"call");
        if (jsv::strict_equals(kind, Value(u"getBindGroupLayout"))) ++groupIndex;
        else if (jsv::strict_equals(kind, Value(u"createBindGroup"))) {
            ++groups;
            const auto entries = jsv::iterate(jsv::get(call, u"entries"), u"entries");
            // mipViews[k] is viewIds[1 + k]; level k + 1 reads mipViews[k].
            NM_CHECK(jsv::strict_equals(jsv::get(entries[0], u"view"), viewIds[1 + groupIndex - 1]));
        } else if (jsv::strict_equals(kind, Value(u"beginRenderPass"))) {
            ++passes;
            const auto colors = jsv::iterate(jsv::get(call, u"colorAttachments"), u"colorAttachments");
            NM_CHECK(jsv::strict_equals(jsv::get(colors[0], u"view"), viewIds[1 + groupIndex]));
        }
    }
    // An 8x8 chain holds 4 levels, so levels 1 to 3 filter: 3 passes.
    NM_CHECK(groupIndex == 3 && groups == 3 && passes == 3);
}

// The format default applies only when the property is undefined. A null
// format stays null in the record and resolves to rgba8unorm.
void test_cube_format_default_applies_only_to_undefined() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    device.takeLog();
    Object noFormat;
    noFormat.set(u"size", Value(8.0));
    backend.createCubeTexture(u"unset", Value(std::move(noFormat)));
    const auto* unset = backend.texture(u"unset");
    NM_CHECK(unset && jsv::strict_equals(unset->format, Value(u"rgba8")) &&
             jsv::strict_equals(unset->gpuFormat, Value(u"rgba8unorm")));
    Object nullFormat;
    nullFormat.set(u"size", Value(8.0));
    nullFormat.set(u"format", Value::null());
    backend.createCubeTexture(u"nulled", Value(std::move(nullFormat)));
    const auto* nulled = backend.texture(u"nulled");
    NM_CHECK(nulled && nulled->format.is_null() && jsv::strict_equals(nulled->gpuFormat, Value(u"rgba8unorm")));
}

void test_compiled_async_params_map_node_values_over_globals() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    Pipeline pipeline(Value(Object{}), backend, Pipeline::Options{});
    pipeline.setUniform(u"density", Value(7.0));

    Object globals;
    Object densitySpec;
    densitySpec.set(u"uniform", Value(u"density"));
    densitySpec.set(u"default", Value(0.5));
    globals.set(u"density", Value(std::move(densitySpec)));
    Object seedSpec;
    seedSpec.set(u"default", Value(1.0));
    globals.set(u"seed", Value(std::move(seedSpec)));
    Object effectDef;
    effectDef.set(u"globals", Value(std::move(globals)));
    const Value def(std::move(effectDef));

    Object nodeUniforms;
    nodeUniforms.set(u"density", Value(1.0));
    Object nodeA;
    nodeA.set(u"uniforms", Value(std::move(nodeUniforms)));
    const Value compiledA = pipeline.compiledAsyncParams(Value(std::move(nodeA)), def);
    NM_CHECK(jsv::strict_equals(jsv::member(compiledA, u"density"), Value(1.0)));
    NM_CHECK(jsv::strict_equals(jsv::member(compiledA, u"seed"), Value(1.0)));

    const Value compiledB = pipeline.compiledAsyncParams(Value(Object{}), def);
    NM_CHECK(jsv::strict_equals(jsv::member(compiledB, u"density"), Value(0.5)));
    NM_CHECK(jsv::strict_equals(jsv::member(compiledB, u"seed"), Value(1.0)));

    Object nulledUniforms;
    nulledUniforms.set(u"density", Value::null());
    Object nodeC;
    nodeC.set(u"uniforms", Value(std::move(nulledUniforms)));
    const Value compiledC = pipeline.compiledAsyncParams(Value(std::move(nodeC)), def);
    NM_CHECK(jsv::strict_equals(jsv::member(compiledC, u"density"), Value(0.5)));

    Object bareGlobals;
    Object bareSpec;
    bareSpec.set(u"uniform", Value(u"bare"));
    bareGlobals.set(u"bare", Value(std::move(bareSpec)));
    Object bareDef;
    bareDef.set(u"globals", Value(std::move(bareGlobals)));
    const Value compiledD = pipeline.compiledAsyncParams(Value(Object{}), Value(std::move(bareDef)));
    NM_CHECK(jsv::member(compiledD, u"bare").is_undefined());
    NM_CHECK(jsv::strict_equals(jsv::member(compiledD, u"density"), Value(7.0)));
}

}  // namespace

int main() {
    test_releases_a_failed_compute_module();
    test_releases_a_failed_render_module();
    test_releases_a_failed_vertex_module();
    test_releases_nothing_on_success();
    test_overwrite_releases_the_replaced_program();
    test_a_retained_program_survives_the_overwrite_until_the_commit();
    test_release_program_keeps_the_default_vertex_module();
    test_compile_programs_preserves_accepted_programs_on_rollback_and_releases_them_on_commit();
    test_swap_graph_reclaims_the_resources_the_new_graph_drops();
    test_a_refused_swap_preserves_the_accepted_graph();
    test_mrt_pipeline_is_built_for_its_actual_attachments();
    test_depth_eviction_waits_for_the_current_frame();
    test_cube_mipmaps_create_the_face_views();
    test_cube_format_default_applies_only_to_undefined();
    test_generate_scene_specular_mipmaps_filters_the_capture_per_face_level();
    test_generate_scene_specular_mipmaps_skips_a_plain_cube_and_filters_a_2d_chain();
    test_compiled_async_params_map_node_values_over_globals();
    std::printf("test_backend_compile: ok\n");
    return 0;
}
