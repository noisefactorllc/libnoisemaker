#include "check.h"
#include "core/edit/jsv.h"
#include "gpu/backend/backend.h"
#include "gpu/backend/pipeline.h"
#include "gpu/backend/recording_device.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <vector>

namespace {

using libnoisemaker::JsError;
using libnoisemaker::JsString;
using libnoisemaker::backend::Handle;
using libnoisemaker::backend::RecordingDevice;
using libnoisemaker::backend::WebGPUBackend;
using libnoisemaker::Object;
using libnoisemaker::Value;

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
        if (releasedCount_ < released_.size()) released_[releasedCount_++] = object;
        RecordingDevice::release(object);
    }

    std::vector<Handle> created_;
    std::array<Handle, 16> released_{};
    size_t releasedCount_ = 0;

private:
    size_t failAfter_ = 0;
    bool failing_ = false;
};

bool released_a(const DiagnosticDevice& device, Handle handle) {
    for (size_t i = 0; i < device.releasedCount_; ++i) {
        if (device.released_[i] == handle) return true;
    }
    return false;
}

const char16_t* kFragment = u"@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(0.0); }";
const char16_t* kVertex = u"@vertex fn vs() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }";
const char16_t* kCompute = u"@compute @workgroup_size(1) fn main() {}";
// A compute program whose entry point uses one uniform resource, so the pass
// creates a bind group the exception path must release.
const char16_t* kComputeWithParams =
    u"struct Params { a: vec4<f32> };\n"
    u"@group(0) @binding(0) var<uniform> params: Params;\n"
    u"@compute @workgroup_size(1) fn main() { let v = params.a; }";
// A fragment program whose entry point uses one uniform resource, so a pass
// reaches the device's createBindGroup.
const char16_t* kFragmentWithParams =
    u"struct Params { a: vec4<f32> };\n"
    u"@group(0) @binding(0) var<uniform> params: Params;\n"
    u"@fragment fn main() -> @location(0) vec4<f32> { return params.a; }";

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
    NM_CHECK(device.releasedCount_ == 1);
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
    NM_CHECK(device.releasedCount_ == 1);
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
    NM_CHECK(device.releasedCount_ == 2);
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
    NM_CHECK(device.releasedCount_ == 0);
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

class TrackingDevice final : public RecordingDevice {
public:
    size_t failModuleAt = 0;
    size_t failDiagnosticAt = 0;
    bool throwOnCompilationErrors = false;
    bool throwOnCreateRenderPipeline = false;
    bool throwOnCreateComputePipeline = false;
    std::vector<Handle> shaderModules;
    std::vector<Handle> renderPipelines;
    std::vector<Handle> computePipelines;
    std::vector<Handle> released;

    Handle createShaderModule(const JsString& code) override {
        const size_t call = shaderModules.size() + 1;
        if (failModuleAt != 0 && call == failModuleAt) {
            throw libnoisemaker::backend::DeviceError(u"createShaderModule failed");
        }
        const Handle h = RecordingDevice::createShaderModule(code);
        shaderModules.push_back(h);
        return h;
    }

    std::vector<JsString> compilationErrors(Handle) override {
        if (throwOnCompilationErrors) {
            throw JsError(u"OperationError", u"getCompilationInfo did not complete");
        }
        if (failDiagnosticAt != 0 && shaderModules.size() == failDiagnosticAt) {
            return {u"diagnostic failure"};
        }
        return {};
    }

    Handle createRenderPipeline(const libnoisemaker::backend::RenderPipelineDescriptor& descriptor) override {
        if (throwOnCreateRenderPipeline) {
            throw libnoisemaker::backend::DeviceError(u"createRenderPipeline failed");
        }
        const Handle h = RecordingDevice::createRenderPipeline(descriptor);
        renderPipelines.push_back(h);
        return h;
    }

    Handle createComputePipeline(const libnoisemaker::backend::ComputePipelineDescriptor& descriptor) override {
        if (throwOnCreateComputePipeline) {
            throw libnoisemaker::backend::DeviceError(u"createComputePipeline failed");
        }
        const Handle h = RecordingDevice::createComputePipeline(descriptor);
        computePipelines.push_back(h);
        return h;
    }

    void release(Handle object) noexcept override {
        released.push_back(object);
        RecordingDevice::release(object);
    }

    size_t releaseCount(Handle handle) const {
        return static_cast<size_t>(std::count(released.begin(), released.end(), handle));
    }
};

void test_overwrite_releases_superseded_render_program_and_preserves_default_vertex_module() {
    using libnoisemaker::backend::FrameState;
    TrackingDevice device;
    WebGPUBackend backend(device);
    backend.init();

    Object spec1;
    spec1.set(u"wgsl", Value(JsString(kFragment)));
    backend.compileProgram(u"p", Value(std::move(spec1)));
    NM_CHECK(device.shaderModules.size() == 2);  // fragment + defaultVertexModule_
    NM_CHECK(device.renderPipelines.size() == 1);
    const Handle oldFrag = device.shaderModules[0];
    const Handle defaultVertex = device.shaderModules[1];
    const Handle oldEagerPipeline = device.renderPipelines[0];

    // Trigger a lazily cached pipeline variant (blend: true) on the first program.
    Object texSpec;
    texSpec.set(u"width", Value(4.0));
    texSpec.set(u"height", Value(4.0));
    backend.createTexture(u"out", Value(std::move(texSpec)));
    backend.beginFrame();
    Object outputs;
    outputs.set(u"color", Value(u"out"));
    Object pass;
    pass.set(u"program", Value(u"p"));
    pass.set(u"blend", Value(true));
    pass.set(u"outputs", Value(std::move(outputs)));
    backend.executePass(Value(std::move(pass)), FrameState{});
    backend.endFrame();
    NM_CHECK(device.renderPipelines.size() == 2);
    const Handle oldLazyPipeline = device.renderPipelines[1];

    // Overwrite program "p" with a new render program using the shared default vertex module.
    Object spec2;
    spec2.set(u"wgsl", Value(JsString(kFragment)));
    backend.compileProgram(u"p", Value(std::move(spec2)));
    NM_CHECK(device.shaderModules.size() == 3);
    NM_CHECK(device.renderPipelines.size() == 3);
    const Handle newFrag = device.shaderModules[2];
    const Handle newPipeline = device.renderPipelines[2];

    NM_CHECK(device.releaseCount(oldFrag) == 1);
    NM_CHECK(device.releaseCount(oldEagerPipeline) == 1);
    NM_CHECK(device.releaseCount(oldLazyPipeline) == 1);
    NM_CHECK(device.releaseCount(defaultVertex) == 0);
    NM_CHECK(device.releaseCount(newFrag) == 0);
    NM_CHECK(device.releaseCount(newPipeline) == 0);

    // The replacement program and shared default vertex module remain usable.
    backend.beginFrame();
    Object outputs2;
    outputs2.set(u"color", Value(u"out"));
    Object pass2;
    pass2.set(u"program", Value(u"p"));
    pass2.set(u"outputs", Value(std::move(outputs2)));
    backend.executePass(Value(std::move(pass2)), FrameState{});
    backend.endFrame();
}

void test_overwrite_releases_superseded_compute_program_and_lazy_entry_points() {
    using libnoisemaker::backend::FrameState;
    const char16_t* kMultiCompute =
        u"@compute @workgroup_size(1) fn main() {}\n"
        u"@compute @workgroup_size(1) fn step() {}";
    TrackingDevice device;
    WebGPUBackend backend(device);
    backend.init();

    Object spec1;
    spec1.set(u"wgsl", Value(JsString(kMultiCompute)));
    backend.compileProgram(u"c", Value(std::move(spec1)));
    NM_CHECK(device.shaderModules.size() == 1);
    NM_CHECK(device.computePipelines.size() == 1);
    const Handle oldMod = device.shaderModules[0];
    const Handle oldMainPipe = device.computePipelines[0];

    backend.beginFrame();
    Object pass;
    pass.set(u"program", Value(u"c"));
    pass.set(u"entryPoint", Value(u"step"));
    pass.set(u"workgroups", Value(libnoisemaker::Array{Value(1.0), Value(1.0), Value(1.0)}));
    backend.executePass(Value(std::move(pass)), FrameState{});
    backend.endFrame();
    NM_CHECK(device.computePipelines.size() == 2);
    const Handle oldStepPipe = device.computePipelines[1];

    Object spec2;
    spec2.set(u"wgsl", Value(JsString(kMultiCompute)));
    backend.compileProgram(u"c", Value(std::move(spec2)));
    NM_CHECK(device.shaderModules.size() == 2);
    NM_CHECK(device.computePipelines.size() == 3);
    const Handle newMod = device.shaderModules[1];
    const Handle newMainPipe = device.computePipelines[2];

    NM_CHECK(device.releaseCount(oldMod) == 1);
    NM_CHECK(device.releaseCount(oldMainPipe) == 1);
    NM_CHECK(device.releaseCount(oldStepPipe) == 1);
    NM_CHECK(device.releaseCount(newMod) == 0);
    NM_CHECK(device.releaseCount(newMainPipe) == 0);
}

void test_pipeline_recompile_success_releases_replaced_and_rollback_preserves_accepted() {
    using libnoisemaker::Array;
    using libnoisemaker::backend::Pipeline;
    auto makeGraph = [](bool includeSecond) {
        Object p0;
        p0.set(u"wgsl", Value(JsString(kFragment)));
        p0.set(u"vertexWGSL", Value(JsString(kVertex)));
        Object progs;
        progs.set(u"p0", Value(std::move(p0)));
        Object pass0;
        pass0.set(u"id", Value(u"pass0"));
        pass0.set(u"program", Value(u"p0"));
        Array passes;
        passes.emplace_back(std::move(pass0));
        if (includeSecond) {
            Object p1;
            p1.set(u"wgsl", Value(JsString(kCompute)));
            progs.set(u"p1", Value(std::move(p1)));
            Object pass1;
            pass1.set(u"id", Value(u"pass1"));
            pass1.set(u"program", Value(u"p1"));
            passes.emplace_back(std::move(pass1));
        }
        Object graph;
        graph.set(u"passes", Value(std::move(passes)));
        graph.set(u"programs", Value(std::move(progs)));
        return Value(std::move(graph));
    };

    TrackingDevice device;
    WebGPUBackend backend(device);
    Pipeline pipeline(makeGraph(true), backend, Pipeline::Options{});
    backend.init();
    pipeline.compilePrograms();

    NM_CHECK(device.shaderModules.size() == 3);   // p0 frag, p0 vert, p1 comp
    NM_CHECK(device.renderPipelines.size() == 1); // p0 pipe
    NM_CHECK(device.computePipelines.size() == 1); // p1 pipe
    const Handle origP0Frag = device.shaderModules[0];
    const Handle origP0Vert = device.shaderModules[1];
    const Handle origP1Mod = device.shaderModules[2];
    const Handle origP0Pipe = device.renderPipelines[0];
    const Handle origP1Pipe = device.computePipelines[0];

    // Rollback case: candidate replaces p0, then p1 fails diagnostics.
    device.failDiagnosticAt = 6;  // 4=cand p0 frag, 5=cand p0 vert, 6=cand p1 comp
    Value badCandidate = makeGraph(true);
    bool threw = false;
    try {
        pipeline.compilePrograms(&badCandidate);
    } catch (const JsError&) {
        threw = true;
    }
    NM_CHECK(threw);
    NM_CHECK(device.shaderModules.size() == 6);
    NM_CHECK(device.renderPipelines.size() == 2);
    // Candidate handles released; original handles stay live.
    NM_CHECK(device.releaseCount(device.shaderModules[3]) == 1);
    NM_CHECK(device.releaseCount(device.shaderModules[4]) == 1);
    NM_CHECK(device.releaseCount(device.shaderModules[5]) == 1);
    NM_CHECK(device.releaseCount(device.renderPipelines[1]) == 1);
    NM_CHECK(device.releaseCount(origP0Frag) == 0);
    NM_CHECK(device.releaseCount(origP0Vert) == 0);
    NM_CHECK(device.releaseCount(origP0Pipe) == 0);
    NM_CHECK(device.releaseCount(origP1Mod) == 0);
    NM_CHECK(device.releaseCount(origP1Pipe) == 0);

    // Success case: candidate replaces only p0 and succeeds.
    device.failDiagnosticAt = 0;
    Value goodCandidate = makeGraph(false);
    pipeline.compilePrograms(&goodCandidate);
    NM_CHECK(device.shaderModules.size() == 8);
    NM_CHECK(device.renderPipelines.size() == 3);
    // Superseded p0 handles released; untouched p1 and new p0 handles stay live.
    NM_CHECK(device.releaseCount(origP0Frag) == 1);
    NM_CHECK(device.releaseCount(origP0Vert) == 1);
    NM_CHECK(device.releaseCount(origP0Pipe) == 1);
    NM_CHECK(device.releaseCount(origP1Mod) == 0);
    NM_CHECK(device.releaseCount(origP1Pipe) == 0);
    NM_CHECK(device.releaseCount(device.shaderModules[6]) == 0);
    NM_CHECK(device.releaseCount(device.shaderModules[7]) == 0);
    NM_CHECK(device.releaseCount(device.renderPipelines[2]) == 0);
}

void test_mid_compile_throws_release_already_created_handles() {
    // 1. createRenderPipeline throws after main + custom vertex module created; existing program stays live.
    {
        TrackingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        Object initial;
        initial.set(u"wgsl", Value(JsString(kFragment)));
        initial.set(u"vertexWGSL", Value(JsString(kVertex)));
        backend.compileProgram(u"p", Value(std::move(initial)));
        const Handle keepFrag = device.shaderModules[0];
        const Handle keepVert = device.shaderModules[1];
        const Handle keepPipe = device.renderPipelines[0];

        device.throwOnCreateRenderPipeline = true;
        Object failing;
        failing.set(u"wgsl", Value(JsString(kFragment)));
        failing.set(u"vertexWGSL", Value(JsString(kVertex)));
        bool threw = false;
        try {
            backend.compileProgram(u"p", Value(std::move(failing)));
        } catch (const libnoisemaker::backend::DeviceError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.shaderModules.size() == 4);
        NM_CHECK(device.releaseCount(device.shaderModules[2]) == 1);
        NM_CHECK(device.releaseCount(device.shaderModules[3]) == 1);
        NM_CHECK(device.releaseCount(keepFrag) == 0);
        NM_CHECK(device.releaseCount(keepVert) == 0);
        NM_CHECK(device.releaseCount(keepPipe) == 0);
    }

    // 2. createShaderModule for vertexWGSL throws after main module created.
    {
        TrackingDevice device;
        device.failModuleAt = 2;
        WebGPUBackend backend(device);
        backend.init();
        Object spec;
        spec.set(u"wgsl", Value(JsString(kFragment)));
        spec.set(u"vertexWGSL", Value(JsString(kVertex)));
        bool threw = false;
        try {
            backend.compileProgram(u"p", Value(std::move(spec)));
        } catch (const libnoisemaker::backend::DeviceError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.shaderModules.size() == 1);
        NM_CHECK(device.releaseCount(device.shaderModules[0]) == 1);
    }

    // 3. compilationErrors itself throws after module created.
    {
        TrackingDevice device;
        device.throwOnCompilationErrors = true;
        WebGPUBackend backend(device);
        backend.init();
        Object spec;
        spec.set(u"wgsl", Value(JsString(kCompute)));
        bool threw = false;
        try {
            backend.compileProgram(u"c", Value(std::move(spec)));
        } catch (const JsError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.shaderModules.size() == 1);
        NM_CHECK(device.releaseCount(device.shaderModules[0]) == 1);
    }

    // 4. createComputePipeline throws after compute module created.
    {
        TrackingDevice device;
        device.throwOnCreateComputePipeline = true;
        WebGPUBackend backend(device);
        backend.init();
        Object spec;
        spec.set(u"wgsl", Value(JsString(kCompute)));
        bool threw = false;
        try {
            backend.compileProgram(u"c", Value(std::move(spec)));
        } catch (const libnoisemaker::backend::DeviceError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.shaderModules.size() == 1);
        NM_CHECK(device.releaseCount(device.shaderModules[0]) == 1);
    }

    // 5. resolveBlendState throws on non-ASCII blend factor after shader modules created.
    {
        TrackingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        Object spec;
        spec.set(u"wgsl", Value(JsString(kFragment)));
        spec.set(u"vertexWGSL", Value(JsString(kVertex)));
        spec.set(u"blend", Value(libnoisemaker::Array{Value(u"\u00e9"), Value(u"one")}));
        bool threw = false;
        try {
            backend.compileProgram(u"p", Value(std::move(spec)));
        } catch (const JsError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.shaderModules.size() == 2);
        NM_CHECK(device.releaseCount(device.shaderModules[0]) == 1);
        NM_CHECK(device.releaseCount(device.shaderModules[1]) == 1);
    }
}

void test_backend_destructor_releases_live_programs_and_handles_outliving_snapshot() {
    TrackingDevice device;
    Handle releasedFrag = 0;
    Handle releasedVert = 0;
    Handle releasedPipe = 0;
    {
        WebGPUBackend backend(device);
        backend.init();
        Object spec;
        spec.set(u"wgsl", Value(JsString(kFragment)));
        spec.set(u"vertexWGSL", Value(JsString(kVertex)));
        backend.compileProgram(u"p", Value(std::move(spec)));
        releasedFrag = device.shaderModules[0];
        releasedVert = device.shaderModules[1];
        releasedPipe = device.renderPipelines[0];
        NM_CHECK(device.released.empty());
    }
    NM_CHECK(device.releaseCount(releasedFrag) == 1);
    NM_CHECK(device.releaseCount(releasedVert) == 1);
    NM_CHECK(device.releaseCount(releasedPipe) == 1);

    // A snapshot outliving WebGPUBackend does not dereference the gone backend.
    std::unordered_map<JsString, libnoisemaker::backend::ProgramInfo> outliving;
    {
        TrackingDevice shortDevice;
        WebGPUBackend shortBackend(shortDevice);
        shortBackend.init();
        Object spec;
        spec.set(u"wgsl", Value(JsString(kCompute)));
        shortBackend.compileProgram(u"c", Value(std::move(spec)));
        outliving = shortBackend.programsSnapshot();
    }
    outliving.clear();
}

class FullTrackingDevice final : public RecordingDevice {
public:
    std::vector<Handle> samplers;
    std::vector<Handle> textures;
    std::vector<Handle> views;
    std::vector<Handle> buffers;
    std::vector<Handle> shaderModules;
    std::vector<Handle> renderPipelines;
    std::vector<Handle> commandEncoders;
    std::vector<Handle> released;
    std::vector<Handle> destroyedBuffers;
    std::vector<std::function<void()>> deferredCallbacks;
    bool deferWorkDone = false;

    Handle createSampler(const libnoisemaker::backend::SamplerDescriptor& d) override {
        const Handle h = RecordingDevice::createSampler(d);
        samplers.push_back(h);
        return h;
    }
    Handle createTexture(const libnoisemaker::backend::TextureDescriptor& d) override {
        const Handle h = RecordingDevice::createTexture(d);
        textures.push_back(h);
        return h;
    }
    Handle createView(Handle t, const libnoisemaker::backend::TextureViewDescriptor& d) override {
        const Handle h = RecordingDevice::createView(t, d);
        views.push_back(h);
        return h;
    }
    Handle createBuffer(const libnoisemaker::backend::BufferDescriptor& d) override {
        const Handle h = RecordingDevice::createBuffer(d);
        buffers.push_back(h);
        return h;
    }
    Handle createShaderModule(const JsString& code) override {
        const Handle h = RecordingDevice::createShaderModule(code);
        shaderModules.push_back(h);
        return h;
    }
    Handle createRenderPipeline(const libnoisemaker::backend::RenderPipelineDescriptor& d) override {
        const Handle h = RecordingDevice::createRenderPipeline(d);
        renderPipelines.push_back(h);
        return h;
    }
    Handle createCommandEncoder() override {
        const Handle h = RecordingDevice::createCommandEncoder();
        commandEncoders.push_back(h);
        return h;
    }
    void destroyBuffer(Handle buffer) override {
        destroyedBuffers.push_back(buffer);
        RecordingDevice::destroyBuffer(buffer);
    }
    void onSubmittedWorkDone(std::function<void()> callback) override {
        if (deferWorkDone) {
            deferredCallbacks.push_back(std::move(callback));
            return;
        }
        RecordingDevice::onSubmittedWorkDone(std::move(callback));
    }
    void release(Handle object) noexcept override {
        released.push_back(object);
        RecordingDevice::release(object);
    }
    size_t releaseCount(Handle h) const {
        return size_t(std::count(released.begin(), released.end(), h));
    }
};

void test_backend_destructor_releases_cached_device_resources_and_guards_retired_buffers() {
    using libnoisemaker::backend::FrameState;
    FullTrackingDevice device;
    device.deferWorkDone = true;
    Handle defaultVert = 0;
    Handle resampleMod = 0;
    Handle resamplePipe = 0;
    Handle openEncoder = 0;
    std::vector<Handle> initSamplers;
    Handle dummyTex = 0;
    Handle dummyView = 0;
    std::vector<Handle> uniformAndStorageBuffers;
    std::vector<Handle> fallbackHandles;

    {
        WebGPUBackend backend(device);
        backend.init();
        initSamplers = device.samplers;
        NM_CHECK(initSamplers.size() == 4);
        NM_CHECK(device.textures.size() == 1);
        NM_CHECK(device.views.size() == 1);
        dummyTex = device.textures[0];
        dummyView = device.views[0];

        // Trigger defaultVertexModule_, uniform buffers, and a resample pipeline.
        Object renderSpec;
        renderSpec.set(u"wgsl", Value(JsString(kFragment)));
        backend.compileProgram(u"r", Value(std::move(renderSpec)));
        NM_CHECK(device.shaderModules.size() >= 2);
        defaultVert = device.shaderModules[1];

        Object srcSpec;
        srcSpec.set(u"width", Value(4.0));
        srcSpec.set(u"height", Value(4.0));
        backend.createTexture(u"src", Value(std::move(srcSpec)));
        Object dstSpec;
        dstSpec.set(u"width", Value(8.0));
        dstSpec.set(u"height", Value(8.0));
        backend.createTexture(u"dst", Value(std::move(dstSpec)));
        const size_t modsBeforeResample = device.shaderModules.size();
        const size_t pipesBeforeResample = device.renderPipelines.size();
        backend.copyTextureScaled(u"src", u"dst");
        NM_CHECK(device.shaderModules.size() == modsBeforeResample + 1);
        NM_CHECK(device.renderPipelines.size() == pipesBeforeResample + 1);
        resampleMod = device.shaderModules.back();
        resamplePipe = device.renderPipelines.back();

        // Trigger a storage buffer grow/retire in endFrame with a deferred work-done callback,
        // plus bufferToTexture module+pipeline and fallback storage texture+view.
        Object computeSpec;
        computeSpec.set(u"wgsl", Value(uR"(
            @group(0) @binding(0) var<storage, read_write> output_buffer: array<vec4<f32>>;
            @group(0) @binding(1) var output_texture: texture_storage_2d<rgba16float, write>;
            @compute @workgroup_size(1) fn main() {}
        )"));
        backend.compileProgram(u"c", Value(std::move(computeSpec)));
        const size_t texBeforeFallback = device.textures.size();
        const size_t viewsBeforeFallback = device.views.size();
        const size_t modsBeforeB2T = device.shaderModules.size();
        const size_t pipesBeforeB2T = device.renderPipelines.size();
        auto runCompute = [&](double w, double h) {
            backend.beginFrame();
            Object outputs;
            outputs.set(u"color", Value(u"dst"));
            Object pass;
            pass.set(u"program", Value(u"c"));
            pass.set(u"type", Value(u"compute"));
            pass.set(u"outputs", Value(std::move(outputs)));
            FrameState state;
            state.screenWidth = Value(w);
            state.screenHeight = Value(h);
            backend.executePass(Value(std::move(pass)), state);
            backend.endFrame();
        };
        const size_t bufsBeforeCompute = device.buffers.size();
        runCompute(4.0, 4.0);
        // buffers created in runCompute(4, 4): [0]=storage buffer, [1]=copyBufferToTexture params buffer
        NM_CHECK(device.buffers.size() == bufsBeforeCompute + 2);
        const Handle retiredStorageBuf = device.buffers[bufsBeforeCompute];
        const Handle paramsBuf1 = device.buffers[bufsBeforeCompute + 1];

        runCompute(32.0, 32.0); // grows output_buffer and retires the first one into onSubmittedWorkDone
        // buffers created in runCompute(32, 32): [2]=grown storage buffer, [3]=params buffer
        NM_CHECK(device.buffers.size() == bufsBeforeCompute + 4);
        const Handle liveStorageBuf = device.buffers[bufsBeforeCompute + 2];
        const Handle paramsBuf2 = device.buffers[bufsBeforeCompute + 3];
        NM_CHECK(device.deferredCallbacks.size() == 1);
        NM_CHECK(device.releaseCount(retiredStorageBuf) == 0);
        NM_CHECK(device.releaseCount(liveStorageBuf) == 0);
        NM_CHECK(device.textures.size() == texBeforeFallback + 2);
        NM_CHECK(device.views.size() == viewsBeforeFallback + 2);
        NM_CHECK(device.shaderModules.size() == modsBeforeB2T + 1);
        NM_CHECK(device.renderPipelines.size() == pipesBeforeB2T + 1);
        const Handle fallbackTex1 = device.textures[texBeforeFallback];
        const Handle fallbackTex2 = device.textures[texBeforeFallback + 1];
        const Handle fallbackView1 = device.views[viewsBeforeFallback];
        const Handle fallbackView2 = device.views[viewsBeforeFallback + 1];
        const Handle b2tMod = device.shaderModules[modsBeforeB2T];
        const Handle b2tPipe = device.renderPipelines[pipesBeforeB2T];
        uniformAndStorageBuffers = {retiredStorageBuf, liveStorageBuf, paramsBuf1, paramsBuf2};
        fallbackHandles = {fallbackTex1, fallbackTex2, fallbackView1, fallbackView2, b2tMod, b2tPipe};

        // Leave a command encoder open across destruction.
        backend.beginFrame();
        openEncoder = device.commandEncoders.back();
    }

    for (Handle s : initSamplers) NM_CHECK(device.releaseCount(s) == 1);
    NM_CHECK(device.releaseCount(dummyTex) == 1);
    NM_CHECK(device.releaseCount(dummyView) == 1);
    NM_CHECK(device.releaseCount(defaultVert) == 1);
    NM_CHECK(device.releaseCount(resampleMod) == 1);
    NM_CHECK(device.releaseCount(resamplePipe) == 1);
    NM_CHECK(device.releaseCount(openEncoder) == 1);
    for (Handle h : fallbackHandles) NM_CHECK(device.releaseCount(h) == 1);
    for (Handle b : uniformAndStorageBuffers) NM_CHECK(device.releaseCount(b) == 1);
    // The pending retired storage buffer was released by ~WebGPUBackend() without
    // calling destroyBuffer() early while submitted GPU work may still reference it.
    NM_CHECK(std::count(device.destroyedBuffers.begin(), device.destroyedBuffers.end(), uniformAndStorageBuffers[0]) == 0);

    // Firing the deferred retired-storage-buffer callback AFTER backend destruction
    // must be a safe no-op (not double-release, destroy, or dereference a dead backend).
    const size_t destroyedBefore = device.destroyedBuffers.size();
    const size_t releasedBefore = device.released.size();
    for (auto& cb : device.deferredCallbacks) cb();
    NM_CHECK(device.destroyedBuffers.size() == destroyedBefore);
    NM_CHECK(device.released.size() == releasedBefore);
    NM_CHECK(device.releaseCount(uniformAndStorageBuffers[0]) == 1);

    // When the deferred callback fires BEFORE backend destruction, it destroys and
    // releases the retired storage buffer once, and ~WebGPUBackend() does not double-release it.
    {
        FullTrackingDevice liveDevice;
        liveDevice.deferWorkDone = true;
        Handle retiredHandle = 0;
        Handle liveHandle = 0;
        {
            WebGPUBackend backend(liveDevice);
            backend.init();
            Object computeSpec;
            computeSpec.set(u"wgsl", Value(u"@group(0) @binding(0) var<storage, read_write> output_buffer: array<vec4<f32>>;\n"
                                           u"@compute @workgroup_size(1) fn main() {}"));
            backend.compileProgram(u"c", Value(std::move(computeSpec)));
            auto run = [&](double w, double h) {
                backend.beginFrame();
                Object pass;
                pass.set(u"program", Value(u"c"));
                pass.set(u"type", Value(u"compute"));
                FrameState state;
                state.screenWidth = Value(w);
                state.screenHeight = Value(h);
                backend.executePass(Value(std::move(pass)), state);
                backend.endFrame();
            };
            run(4.0, 4.0);
            run(32.0, 32.0);
            NM_CHECK(liveDevice.buffers.size() == 2);
            retiredHandle = liveDevice.buffers[0];
            liveHandle = liveDevice.buffers[1];
            NM_CHECK(liveDevice.deferredCallbacks.size() == 1);
            liveDevice.deferredCallbacks[0]();
            NM_CHECK(std::count(liveDevice.destroyedBuffers.begin(), liveDevice.destroyedBuffers.end(), retiredHandle) == 1);
            NM_CHECK(liveDevice.releaseCount(retiredHandle) == 1);
            NM_CHECK(liveDevice.releaseCount(liveHandle) == 0);
        }
        NM_CHECK(liveDevice.releaseCount(retiredHandle) == 1);
        NM_CHECK(liveDevice.releaseCount(liveHandle) == 1);
    }
}

class FaultInjectingDevice final : public RecordingDevice {
public:
    bool throwOnMapRead = false;
    bool throwOnWriteBuffer = false;
    bool throwOnCreateBindGroup = false;
    bool throwOnSetBindGroup = false;
    bool throwOnSubmit = false;
    size_t failCreateViewAt = 0;
    size_t failBeginRenderPassAt = 0;
    size_t createViewCalls = 0;
    size_t beginRenderPassCalls = 0;

    std::vector<Handle> commandEncoders;
    std::vector<Handle> commandBuffers;
    std::vector<Handle> bindGroups;
    std::vector<Handle> views;
    std::vector<Handle> textures;
    std::vector<Handle> buffers;
    std::vector<Handle> renderPasses;
    std::vector<Handle> destroyedBuffers;
    std::vector<Handle> released;

    Handle createTexture(const libnoisemaker::backend::TextureDescriptor& descriptor) override {
        const Handle h = RecordingDevice::createTexture(descriptor);
        textures.push_back(h);
        return h;
    }

    Handle createView(Handle texture, const libnoisemaker::backend::TextureViewDescriptor& descriptor) override {
        ++createViewCalls;
        if (failCreateViewAt != 0 && createViewCalls == failCreateViewAt) {
            throw libnoisemaker::backend::DeviceError(u"createView failed");
        }
        const Handle h = RecordingDevice::createView(texture, descriptor);
        views.push_back(h);
        return h;
    }

    Handle createBuffer(const libnoisemaker::backend::BufferDescriptor& descriptor) override {
        const Handle h = RecordingDevice::createBuffer(descriptor);
        buffers.push_back(h);
        return h;
    }

    void destroyBuffer(Handle buffer) override {
        destroyedBuffers.push_back(buffer);
        RecordingDevice::destroyBuffer(buffer);
    }

    void writeBuffer(Handle buffer, double offset, const std::vector<uint8_t>& bytes) override {
        if (throwOnWriteBuffer) throw libnoisemaker::backend::DeviceError(u"writeBuffer failed");
        RecordingDevice::writeBuffer(buffer, offset, bytes);
    }

    Handle createBindGroup(Handle layout, const std::vector<libnoisemaker::backend::BindGroupEntry>& entries) override {
        if (throwOnCreateBindGroup) throw libnoisemaker::backend::DeviceError(u"createBindGroup failed");
        const Handle h = RecordingDevice::createBindGroup(layout, entries);
        bindGroups.push_back(h);
        return h;
    }

    Handle createCommandEncoder() override {
        const Handle h = RecordingDevice::createCommandEncoder();
        commandEncoders.push_back(h);
        return h;
    }

    Handle beginRenderPass(Handle encoder, const libnoisemaker::backend::RenderPassDescriptor& descriptor) override {
        ++beginRenderPassCalls;
        if (failBeginRenderPassAt != 0 && beginRenderPassCalls == failBeginRenderPassAt) {
            throw libnoisemaker::backend::DeviceError(u"beginRenderPass failed");
        }
        const Handle h = RecordingDevice::beginRenderPass(encoder, descriptor);
        renderPasses.push_back(h);
        return h;
    }

    void setBindGroup(Handle pass, double index, Handle group) override {
        if (throwOnSetBindGroup) throw libnoisemaker::backend::DeviceError(u"setBindGroup failed");
        RecordingDevice::setBindGroup(pass, index, group);
    }

    Handle finish(Handle encoder) override {
        const Handle h = RecordingDevice::finish(encoder);
        commandBuffers.push_back(h);
        return h;
    }

    void submit(const std::vector<Handle>& commandBuffersArg) override {
        if (throwOnSubmit) throw libnoisemaker::backend::DeviceError(u"submit failed");
        RecordingDevice::submit(commandBuffersArg);
    }

    std::vector<uint8_t> mapRead(Handle buffer) override {
        if (throwOnMapRead) throw JsError(u"OperationError", u"mapAsync failed");
        return RecordingDevice::mapRead(buffer);
    }

    void release(Handle object) noexcept override {
        released.push_back(object);
        RecordingDevice::release(object);
    }

    size_t releaseCount(Handle handle) const {
        return static_cast<size_t>(std::count(released.begin(), released.end(), handle));
    }

    size_t destroyBufferCount(Handle handle) const {
        return static_cast<size_t>(std::count(destroyedBuffers.begin(), destroyedBuffers.end(), handle));
    }
};

void test_exception_paths_and_abandoned_frame_release_transient_handles() {
    using libnoisemaker::backend::FrameState;

    // 1. Re-entering beginFrame() after an abandoned frame releases the prior command encoder.
    {
        FaultInjectingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        backend.beginFrame();
        NM_CHECK(device.commandEncoders.size() == 1);
        const Handle firstEncoder = device.commandEncoders[0];
        backend.beginFrame();
        NM_CHECK(device.commandEncoders.size() == 2);
        NM_CHECK(device.releaseCount(firstEncoder) == 1);
        backend.endFrame();
    }

    // 2. executeComputePass() releases bindGroup when resolveWorkgroups() throws.
    {
        FaultInjectingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        Object spec;
        spec.set(u"wgsl", Value(JsString(kComputeWithParams)));
        backend.compileProgram(u"c", Value(std::move(spec)));
        backend.beginFrame();
        Object pass;
        pass.set(u"id", Value(u"p0"));
        pass.set(u"program", Value(u"c"));
        bool threw = false;
        try {
            backend.executePass(Value(std::move(pass)), FrameState{});
        } catch (const libnoisemaker::backend::ThrownValue&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.bindGroups.size() == 1);
        NM_CHECK(device.releaseCount(device.bindGroups[0]) == 1);
        backend.endFrame();
    }

    // 2b. A pass whose entry point uses no resources creates no bind group,
    //     so executeComputePass() skips setBindGroup for it.
    {
        FaultInjectingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        Object spec;
        spec.set(u"wgsl", Value(JsString(kCompute)));
        backend.compileProgram(u"c", Value(std::move(spec)));
        backend.beginFrame();
        Object pass;
        pass.set(u"id", Value(u"p0"));
        pass.set(u"program", Value(u"c"));
        bool threw = false;
        try {
            backend.executePass(Value(std::move(pass)), FrameState{});
        } catch (const libnoisemaker::backend::ThrownValue&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.bindGroups.empty());
        backend.endFrame();
    }

    // 3. executeRenderPass() releases depth view when encoder() throws (no active frame)
    //    and releases passEncoder when createBindGroup() throws.
    {
        FaultInjectingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        Object spec;
        spec.set(u"wgsl", Value(JsString(kFragmentWithParams)));
        backend.compileProgram(u"mesh", Value(std::move(spec)));
        Object texSpec;
        texSpec.set(u"width", Value(4.0));
        texSpec.set(u"height", Value(4.0));
        backend.createTexture(u"out", Value(std::move(texSpec)));
        const size_t viewsBefore = device.views.size();

        Object outputs;
        outputs.set(u"color", Value(u"out"));
        Object pass;
        pass.set(u"program", Value(u"mesh"));
        pass.set(u"drawMode", Value(u"triangles"));
        pass.set(u"outputs", Value(std::move(outputs)));
        bool threw = false;
        try {
            backend.executePass(Value(std::move(pass)), FrameState{});
        } catch (const JsError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.views.size() == viewsBefore + 1);
        NM_CHECK(device.releaseCount(device.views.back()) == 1);

        // Now with an active frame, fail createBindGroup() after beginRenderPass().
        backend.beginFrame();
        device.throwOnCreateBindGroup = true;
        Object outputs2;
        outputs2.set(u"color", Value(u"out"));
        Object pass2;
        pass2.set(u"program", Value(u"mesh"));
        pass2.set(u"outputs", Value(std::move(outputs2)));
        threw = false;
        try {
            backend.executePass(Value(std::move(pass2)), FrameState{});
        } catch (const libnoisemaker::backend::DeviceError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.renderPasses.size() == 1);
        NM_CHECK(device.releaseCount(device.renderPasses[0]) == 1);
        device.throwOnCreateBindGroup = false;
        backend.endFrame();
    }

    // 4. readPixels() destroys and releases stagingBuffer when mapRead() throws.
    {
        FaultInjectingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        Object texSpec;
        texSpec.set(u"width", Value(4.0));
        texSpec.set(u"height", Value(4.0));
        backend.createTexture(u"src", Value(std::move(texSpec)));
        device.throwOnMapRead = true;
        bool threw = false;
        try {
            (void)backend.readPixels(u"src");
        } catch (const JsError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.buffers.size() == 1);
        NM_CHECK(device.destroyBufferCount(device.buffers[0]) == 1);
        NM_CHECK(device.releaseCount(device.buffers[0]) == 1);
    }

    // 5. copyTextureScaled() destroys and releases dimsBuffer when writeBuffer() throws.
    {
        FaultInjectingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        Object s1;
        s1.set(u"width", Value(4.0));
        s1.set(u"height", Value(4.0));
        backend.createTexture(u"src", Value(std::move(s1)));
        Object s2;
        s2.set(u"width", Value(8.0));
        s2.set(u"height", Value(8.0));
        backend.createTexture(u"dst", Value(std::move(s2)));
        device.throwOnWriteBuffer = true;
        bool threw = false;
        try {
            backend.copyTextureScaled(u"src", u"dst");
        } catch (const libnoisemaker::backend::DeviceError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.buffers.size() == 1);
        NM_CHECK(device.destroyBufferCount(device.buffers[0]) == 1);
        NM_CHECK(device.releaseCount(device.buffers[0]) == 1);
    }

    // 6. copyBufferToTexture() releases paramsBuffer and bindGroup when beginRenderPass() throws.
    {
        FaultInjectingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        Object compSpec;
        compSpec.set(u"wgsl", Value(u"@group(0) @binding(0) var<storage, read_write> output_buffer: array<vec4<f32>>;\n"
                                    u"@compute @workgroup_size(1) fn main() {}"));
        backend.compileProgram(u"c", Value(std::move(compSpec)));
        Object texSpec;
        texSpec.set(u"width", Value(4.0));
        texSpec.set(u"height", Value(4.0));
        backend.createTexture(u"out", Value(std::move(texSpec)));
        backend.beginFrame();
        device.failBeginRenderPassAt = 1;
        Object outputs;
        outputs.set(u"color", Value(u"out"));
        Object pass;
        pass.set(u"program", Value(u"c"));
        pass.set(u"outputs", Value(std::move(outputs)));
        FrameState state;
        state.screenWidth = Value(4.0);
        state.screenHeight = Value(4.0);
        bool threw = false;
        try {
            backend.executePass(Value(std::move(pass)), state);
        } catch (const libnoisemaker::backend::DeviceError&) {
            threw = true;
        }
        NM_CHECK(threw);
        // buffers[0] = storage buffer, buffers[1] = paramsBuffer
        NM_CHECK(device.buffers.size() == 2);
        NM_CHECK(device.bindGroups.size() == 2);
        NM_CHECK(device.releaseCount(device.bindGroups[1]) == 1);
        NM_CHECK(device.releaseCount(device.buffers[1]) == 1);
        backend.endFrame();
    }

    // 7. createTexture() releases texture and earlier views when a later createView() throws.
    {
        FaultInjectingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        const size_t texturesBefore = device.textures.size();
        const size_t viewsBefore = device.views.size();
        // init() created 1 view; fail on the 3rd total createView (mip level 1 of mipmapped 4x4 texture).
        device.failCreateViewAt = device.createViewCalls + 2;
        Object texSpec;
        texSpec.set(u"width", Value(4.0));
        texSpec.set(u"height", Value(4.0));
        texSpec.set(u"mipmaps", Value(true));
        bool threw = false;
        try {
            backend.createTexture(u"mip", Value(std::move(texSpec)));
        } catch (const libnoisemaker::backend::DeviceError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.textures.size() == texturesBefore + 1);
        NM_CHECK(device.views.size() == viewsBefore + 1);
        NM_CHECK(device.releaseCount(device.textures.back()) == 1);
        NM_CHECK(device.releaseCount(device.views.back()) == 1);
    }

    // 8. uniformBuffer() releases buffer when writeBuffer() throws.
    {
        FaultInjectingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        Object spec;
        spec.set(u"wgsl", Value(u"struct Uniforms { gain: f32, }\n"
                                u"@group(0) @binding(0) var<uniform> u: Uniforms;\n"
                                u"@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(u.gain); }"));
        backend.compileProgram(u"uprog", Value(std::move(spec)));
        Object texSpec;
        texSpec.set(u"width", Value(4.0));
        texSpec.set(u"height", Value(4.0));
        backend.createTexture(u"out", Value(std::move(texSpec)));
        backend.beginFrame();
        device.throwOnWriteBuffer = true;
        Object outputs;
        outputs.set(u"color", Value(u"out"));
        Object uniforms;
        uniforms.set(u"gain", Value(0.5));
        Object pass;
        pass.set(u"program", Value(u"uprog"));
        pass.set(u"outputs", Value(std::move(outputs)));
        pass.set(u"uniforms", Value(std::move(uniforms)));
        bool threw = false;
        try {
            backend.executePass(Value(std::move(pass)), FrameState{});
        } catch (const libnoisemaker::backend::DeviceError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.buffers.size() == 1);
        NM_CHECK(device.releaseCount(device.buffers[0]) == 1);
        NM_CHECK(device.renderPasses.size() == 1);
        NM_CHECK(device.releaseCount(device.renderPasses[0]) == 1);
        device.throwOnWriteBuffer = false;
        backend.endFrame();
    }

    // 9. executeMRTRenderPass() releases passEncoder and bindGroup when setBindGroup() throws.
    {
        FaultInjectingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        Object spec;
        spec.set(u"wgsl", Value(uR"(
            struct Uniforms { gain: f32, }
            @group(0) @binding(0) var<uniform> u: Uniforms;
            struct Result {
                @location(0) first: vec4f,
                @location(1) second: vec4f,
            }
            @fragment fn main(@location(0) uv: vec2f) -> Result {
                return Result(vec4f(uv, u.gain, 1.0), vec4f(u.gain));
            }
        )"));
        backend.compileProgram(u"mrt", Value(std::move(spec)));
        Object texSpec0;
        texSpec0.set(u"width", Value(4.0));
        texSpec0.set(u"height", Value(4.0));
        backend.createTexture(u"out0", Value(std::move(texSpec0)));
        Object texSpec1;
        texSpec1.set(u"width", Value(4.0));
        texSpec1.set(u"height", Value(4.0));
        backend.createTexture(u"out1", Value(std::move(texSpec1)));
        backend.beginFrame();
        device.throwOnSetBindGroup = true;
        Object outputs;
        outputs.set(u"first", Value(u"out0"));
        outputs.set(u"second", Value(u"out1"));
        Object uniforms;
        uniforms.set(u"gain", Value(0.5));
        Object pass;
        pass.set(u"program", Value(u"mrt"));
        pass.set(u"outputs", Value(std::move(outputs)));
        pass.set(u"uniforms", Value(std::move(uniforms)));
        bool threw = false;
        try {
            backend.executePass(Value(std::move(pass)), FrameState{});
        } catch (const libnoisemaker::backend::DeviceError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.renderPasses.size() == 1);
        NM_CHECK(device.bindGroups.size() == 1);
        NM_CHECK(device.releaseCount(device.renderPasses[0]) == 1);
        NM_CHECK(device.releaseCount(device.bindGroups[0]) == 1);
        device.throwOnSetBindGroup = false;
        backend.endFrame();
    }

    // 10. createTexture3D() releases texture and leaves it unregistered when createView() throws.
    {
        FaultInjectingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        const size_t texturesBefore = device.textures.size();
        device.failCreateViewAt = device.createViewCalls + 1;
        Object texSpec;
        texSpec.set(u"width", Value(4.0));
        texSpec.set(u"height", Value(4.0));
        texSpec.set(u"depth", Value(4.0));
        bool threw = false;
        try {
            backend.createTexture3D(u"vol", Value(std::move(texSpec)));
        } catch (const libnoisemaker::backend::DeviceError&) {
            threw = true;
        }
        NM_CHECK(threw);
        NM_CHECK(device.textures.size() == texturesBefore + 1);
        NM_CHECK(device.releaseCount(device.textures.back()) == 1);
        NM_CHECK(backend.texture(u"vol") == nullptr);
    }

    // 11. endFrame() releases the finished command buffer when submit() throws
    //     without double-releasing the encoder already consumed by finish().
    {
        FaultInjectingDevice device;
        Handle encoderHandle = 0;
        Handle commandBufferHandle = 0;
        {
            WebGPUBackend backend(device);
            backend.init();
            backend.beginFrame();
            NM_CHECK(device.commandEncoders.size() == 1);
            encoderHandle = device.commandEncoders[0];
            device.throwOnSubmit = true;
            bool threw = false;
            try {
                backend.endFrame();
            } catch (const libnoisemaker::backend::DeviceError&) {
                threw = true;
            }
            NM_CHECK(threw);
            NM_CHECK(device.commandBuffers.size() == 1);
            commandBufferHandle = device.commandBuffers[0];
            NM_CHECK(device.releaseCount(commandBufferHandle) == 1);
        }
        NM_CHECK(device.releaseCount(commandBufferHandle) == 1);
        NM_CHECK(device.releaseCount(encoderHandle) == 0);
    }
}

void test_wgsl_shared_include_expansion_and_fail_closed() {
    using libnoisemaker::wgsl::preprocessIncludes;

    // 1. Active #include "shared/hash.wgsl" expands verbatim; commented includes stay untouched.
    const JsString src =
        u"// #include \"shared/missing.wgsl\"\n"
        u"/* #include \"shared/also_missing.wgsl\" */\n"
        u"#include \"shared/hash.wgsl\"\n"
        u"@fragment fn main() -> @location(0) vec4<f32> {\n"
        u"    return vec4<f32>(nm_hash_to_unorm(nm_hash_u32(42u)), 0.0, 0.0, 1.0);\n"
        u"}\n";
    const JsString expanded = preprocessIncludes(src);
    NM_CHECK(expanded.find(u"fn nm_hash_u32(") != JsString::npos);
    NM_CHECK(expanded.find(u"fn nm_pcg3d(") != JsString::npos);
    NM_CHECK(expanded.find(u"fn nm_cell_hash3(") != JsString::npos);
    NM_CHECK(expanded.find(u"#include \"shared/hash.wgsl\"") == JsString::npos);
    NM_CHECK(expanded.find(u"// #include \"shared/missing.wgsl\"") != JsString::npos);

    // 2. Backend compileProgram expands #include before creating the shader module.
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    Object spec;
    spec.set(u"wgsl", Value(src));
    backend.compileProgram(u"hash_probe", Value(std::move(spec)));
    bool sawHashHelper = false;
    for (const auto& call : device.takeLog()) {
        if (libnoisemaker::jsv::strict_equals(libnoisemaker::jsv::get(call, u"call"), Value(u"createShaderModule"))) {
            const Value code = libnoisemaker::jsv::get(call, u"code");
            if (code.is_string() && code.as_string().find(u"fn nm_hash_u32(") != JsString::npos) {
                sawHashHelper = true;
            }
        }
    }
    NM_CHECK(sawHashHelper);

    // 3. Fail closed on missing, traversal, language mismatch, malformed, and duplicate includes.
    const std::vector<JsString> badCases = {
        u"#include \"shared/unknown.wgsl\"\n",
        u"#include \"shared/../hash.wgsl\"\n",
        u"#include \"shared/hash.glsl\"\n",
        u"#include \"shared/hash.wgsl\" // trailing comment\n",
        u"#include \"shared/hash.wgsl\"\n#include \"shared/hash.wgsl\"\n",
    };
    for (const JsString& bad : badCases) {
        bool threw = false;
        try {
            (void)preprocessIncludes(bad);
        } catch (const JsError&) {
            threw = true;
        }
        NM_CHECK(threw);
    }

    // 4. Canonical nm-include-v1 WGSL digest matches authority SHA-256 framing.
    {
        const JsString digestSrc =
            u"#include \"shared/hash.wgsl\"\n@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }\n";
        const std::string digest = libnoisemaker::wgsl::digestIncludes(digestSrc, u"test/stage.wgsl");
        NM_CHECK(digest == "02239dc298dd84500948c03e80c3d1202a9696296baf3ee034973f9aea23429e");
    }

    // 5. Nested includes via custom resolver, cycle detection, depth > 8 refusal, and enable refusal.
    {
        using libnoisemaker::wgsl::IncludeResolver;
        IncludeResolver nested = [](const JsString& target) -> std::optional<JsString> {
            if (target == u"shared/outer.wgsl") return JsString(u"#include \"shared/inner.wgsl\"\nconst OUTER: u32 = 1u;\n");
            if (target == u"shared/inner.wgsl") return JsString(u"const INNER: u32 = 2u;\n");
            if (target == u"shared/cycle_a.wgsl") return JsString(u"#include \"shared/cycle_b.wgsl\"\n");
            if (target == u"shared/cycle_b.wgsl") return JsString(u"#include \"shared/cycle_a.wgsl\"\n");
            if (target == u"shared/bad_enable.wgsl") return JsString(u"enable f16;\n");
            return std::nullopt;
        };
        const JsString expandedNested = preprocessIncludes(u"#include \"shared/outer.wgsl\"\n", nested);
        NM_CHECK(expandedNested.find(u"const INNER: u32 = 2u;") != JsString::npos);
        NM_CHECK(expandedNested.find(u"const OUTER: u32 = 1u;") != JsString::npos);

        for (const JsString& bad : {JsString(u"#include \"shared/cycle_a.wgsl\"\n"),
                                    JsString(u"#include \"shared/bad_enable.wgsl\"\n")}) {
            bool threw = false;
            try { (void)preprocessIncludes(bad, nested); } catch (const JsError&) { threw = true; }
            NM_CHECK(threw);
        }

        IncludeResolver deep = [](const JsString& target) -> std::optional<JsString> {
            for (int i = 0; i <= 10; ++i) {
                const JsString name = u"shared/d" + libnoisemaker::utf8_to_js(std::to_string(i)) + u".wgsl";
                if (target == name) {
                    if (i < 10) return u"#include \"shared/d" + libnoisemaker::utf8_to_js(std::to_string(i + 1)) + u".wgsl\"\n";
                    return JsString(u"const LEAF: u32 = 0u;\n");
                }
            }
            return std::nullopt;
        };
        bool depthThrew = false;
        try { (void)preprocessIncludes(u"#include \"shared/d0.wgsl\"\n", deep); } catch (const JsError&) { depthThrew = true; }
        NM_CHECK(depthThrew);
    }

    // 6. Legacy 1.x Pipeline refuses #include on built-in passes while allowing #include on user.* passes.
    {
        const JsString wgslWithInclude =
            u"#include \"shared/hash.wgsl\"\n"
            u"@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(nm_hash_to_unorm(nm_hash_u32(7u)), 0.0, 0.0, 1.0); }\n";
        auto makeGraph = [&](const char16_t* effectNs, const char16_t* effectKey) {
            Object progSpec;
            progSpec.set(u"wgsl", Value(wgslWithInclude));
            Object programs;
            programs.set(u"p0", Value(std::move(progSpec)));
            Object pass;
            pass.set(u"id", Value(u"pass_0"));
            pass.set(u"program", Value(u"p0"));
            pass.set(u"effectNamespace", Value(effectNs));
            pass.set(u"effectKey", Value(effectKey));
            pass.set(u"inputs", Value(Object{}));
            pass.set(u"outputs", Value(Object{}));
            libnoisemaker::Array passes;
            passes.push_back(Value(std::move(pass)));
            Object graph;
            graph.set(u"shaders", Value(u"1"));
            graph.set(u"shadersEdition", Value(u"1.5.48"));
            graph.set(u"passes", Value(std::move(passes)));
            graph.set(u"programs", Value(std::move(programs)));
            return Value(std::move(graph));
        };
        {
            RecordingDevice dev;
            WebGPUBackend be(dev);
            be.init();
            libnoisemaker::backend::Pipeline pipe(makeGraph(u"synth", u"synth.noise"), be,
                                                  libnoisemaker::backend::Pipeline::Options{});
            bool threw = false;
            try { pipe.compilePrograms(); } catch (const JsError&) { threw = true; }
            NM_CHECK(threw);
        }
        {
            RecordingDevice dev;
            WebGPUBackend be(dev);
            be.init();
            libnoisemaker::backend::Pipeline pipe(makeGraph(u"user", u"user.custom"), be,
                                                  libnoisemaker::backend::Pipeline::Options{});
            pipe.compilePrograms();
            NM_CHECK(be.program(u"p0") != nullptr);
        }
    }

    // 7. WebGPU integer uniform packing preserves JS Math.round (positive and negative halves).
    {
        libnoisemaker::backend::UniformPacker packer;
        auto packI32 = [&](double v) -> int32_t {
            const auto write = packer.createSingleUniformBuffer(Value(v), u"i32");
            NM_CHECK(write.has_value() && write->bytes.size() >= 4);
            const uint32_t bits = uint32_t(write->bytes[0])
                | (uint32_t(write->bytes[1]) << 8)
                | (uint32_t(write->bytes[2]) << 16)
                | (uint32_t(write->bytes[3]) << 24);
            return static_cast<int32_t>(bits);
        };
        NM_CHECK(packI32(2.5) == 3);
        NM_CHECK(packI32(-2.5) == -2);
        NM_CHECK(packI32(1.4) == 1);
        NM_CHECK(packI32(-1.6) == -2);
    }
}

}  // namespace

int main() {
    test_releases_a_failed_compute_module();
    test_releases_a_failed_render_module();
    test_releases_a_failed_vertex_module();
    test_releases_nothing_on_success();
    test_mrt_pipeline_is_built_for_its_actual_attachments();
    test_depth_eviction_waits_for_the_current_frame();
    test_overwrite_releases_superseded_render_program_and_preserves_default_vertex_module();
    test_overwrite_releases_superseded_compute_program_and_lazy_entry_points();
    test_pipeline_recompile_success_releases_replaced_and_rollback_preserves_accepted();
    test_mid_compile_throws_release_already_created_handles();
    test_backend_destructor_releases_live_programs_and_handles_outliving_snapshot();
    test_backend_destructor_releases_cached_device_resources_and_guards_retired_buffers();
    test_exception_paths_and_abandoned_frame_release_transient_handles();
    test_wgsl_shared_include_expansion_and_fail_closed();
    std::printf("test_backend_compile: ok\n");
    return 0;
}
