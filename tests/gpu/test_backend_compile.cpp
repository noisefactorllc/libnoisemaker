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
    std::printf("test_backend_compile: ok\n");
    return 0;
}
