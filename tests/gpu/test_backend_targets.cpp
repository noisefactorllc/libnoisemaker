#include "check.h"
#include "core/edit/jsv.h"
#include "gpu/backend/backend.h"
#include "gpu/backend/recording_device.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace {

using libnoisemaker::Array;
using libnoisemaker::JsError;
using libnoisemaker::JsString;
using libnoisemaker::Object;
using libnoisemaker::Value;
using libnoisemaker::backend::FrameState;
using libnoisemaker::backend::Pixels;
using libnoisemaker::backend::RecordingDevice;
using libnoisemaker::backend::TextureRecord;
using libnoisemaker::backend::WebGPUBackend;
namespace jsv = libnoisemaker::jsv;

Value missingTargetPass() {
    Object outputs;
    outputs.set(u"color", Value(u"missing"));
    Object pass;
    pass.set(u"program", Value(u"fill"));
    pass.set(u"outputs", Value(std::move(outputs)));
    return Value(std::move(pass));
}

Object textureSpec(double width, double height, const char16_t* format) {
    Object spec;
    spec.set(u"width", Value(width));
    spec.set(u"height", Value(height));
    spec.set(u"format", Value(format));
    return spec;
}

// The dispatch executePass submits for a compute pass, from the recording
// device's log: [x, y, z].
Array dispatchFor(WebGPUBackend& backend, RecordingDevice& device, const Value& pass, const FrameState& state) {
    backend.beginFrame();
    device.takeLog();
    backend.executePass(pass, state);
    backend.endFrame();
    const Array log = device.takeLog();
    for (const Value& call : log) {
        const Value* kind = call.as_object().find(u"call");
        if (kind && jsv::strict_equals(*kind, Value(u"dispatchWorkgroups"))) {
            const Value* args = call.as_object().find(u"args");
            if (args) return args->as_array();
        }
    }
    return {};
}

void checkDispatch(WebGPUBackend& backend, RecordingDevice& device, const Value& pass, const FrameState& state,
                   double x, double y, double z, const char* label) {
    const Array workgroups = dispatchFor(backend, device, pass, state);
    const bool ok = workgroups.size() == 3 && workgroups[0].as_number() == x &&
                    workgroups[1].as_number() == y && workgroups[2].as_number() == z;
    if (!ok) {
        std::printf("dispatch %s: got [%g, %g, %g]\n", label,
                    workgroups.size() > 0 ? workgroups[0].as_number() : 0.0,
                    workgroups.size() > 1 ? workgroups[1].as_number() : 0.0,
                    workgroups.size() > 2 ? workgroups[2].as_number() : 0.0);
    }
    NM_CHECK(ok);
}

void compileComputeProgram(WebGPUBackend& backend) {
    Object spec;
    spec.set(u"wgsl", Value(u"@compute @workgroup_size(8, 8) fn main() {}"));
    backend.compileProgram(u"fill", Value(std::move(spec)));
}

// The RecordingDevice's mapped buffer bytes: 16-bit unit k is
// (k * 40503 + buffer * 11) & 65535, little-endian.
uint8_t mappedByte(size_t index, double buffer) {
    const size_t unit = ((index / 2) * 40503 + size_t(buffer) * 11) & 65535;
    return uint8_t(index % 2 == 0 ? unit & 255 : unit >> 8);
}

// The staging buffer's handle, from the last createBuffer call.
double lastBufferHandle(RecordingDevice& device) {
    const Array log = device.takeLog();
    double handle = -1;
    for (const Value& call : log) {
        const Value* kind = call.as_object().find(u"call");
        if (!kind || !jsv::strict_equals(*kind, Value(u"createBuffer"))) continue;
        if (const Value* id = call.as_object().find(u"id")) handle = id->as_number();
    }
    return handle;
}

void test_render_outputs_and_explicit_sizes_win() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    compileComputeProgram(backend);
    backend.createTexture(u"render_write", Value(textureSpec(17, 9, u"rgba8")));
    FrameState state;
    state.screenWidth = Value(256.0);
    state.screenHeight = Value(256.0);

    Object outputs;
    outputs.set(u"other", Value(u"render_write"));
    outputs.set(u"color", Value(u"render_write"));
    Object pass;
    pass.set(u"id", Value(u"outputs_pass"));
    pass.set(u"program", Value(u"fill"));
    pass.set(u"outputs", Value(std::move(outputs)));
    checkDispatch(backend, device, Value(std::move(pass)), state, 3, 2, 1, "outputs.color target");

    Object size;
    size.set(u"width", Value(5.0));
    size.set(u"height", Value(7.0));
    Object sized;
    sized.set(u"id", Value(u"sized_pass"));
    sized.set(u"program", Value(u"fill"));
    sized.set(u"size", Value(std::move(size)));
    checkDispatch(backend, device, Value(std::move(sized)), state, 5, 7, 1, "explicit size");

    Array explicitWorkgroups{Value(7.0), Value(3.0), Value(4.0)};
    Object grouped;
    grouped.set(u"id", Value(u"grouped_pass"));
    grouped.set(u"program", Value(u"fill"));
    grouped.set(u"workgroups", Value(std::move(explicitWorkgroups)));
    checkDispatch(backend, device, Value(std::move(grouped)), state, 7, 3, 4, "explicit workgroups");
}

void test_dispatch_counts_every_volume_layer_and_any_output() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    compileComputeProgram(backend);
    Object volume = textureSpec(16, 16, u"r8");
    volume.set(u"depth", Value(4.0));
    backend.createTexture3D(u"volume", Value(std::move(volume)));
    FrameState state;
    state.screenWidth = Value(64.0);
    state.screenHeight = Value(64.0);

    Object outputs;
    outputs.set(u"value", Value(u"volume"));
    Object pass;
    pass.set(u"id", Value(u"volume_pass"));
    pass.set(u"program", Value(u"fill"));
    pass.set(u"outputs", Value(std::move(outputs)));
    checkDispatch(backend, device, Value(std::move(pass)), state, 2, 2, 4, "3D output depth");

    backend.createTexture(u"plain", Value(textureSpec(17, 9, u"rgba8")));
    Object otherOutputs;
    otherOutputs.set(u"value", Value(u"plain"));
    Object otherPass;
    otherPass.set(u"id", Value(u"other_pass"));
    otherPass.set(u"program", Value(u"fill"));
    otherPass.set(u"outputs", Value(std::move(otherOutputs)));
    checkDispatch(backend, device, Value(std::move(otherPass)), state, 3, 2, 1, "non-color output");
}

void test_falls_back_to_the_screen_and_refuses_an_unresolved_dispatch() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    compileComputeProgram(backend);
    FrameState state;
    state.screenWidth = Value(80.0);
    state.screenHeight = Value(40.0);
    checkDispatch(backend, device, missingTargetPass(), state, 10, 5, 1, "screen fallback");
    bool threw = false;
    try {
        dispatchFor(backend, device, missingTargetPass(), FrameState());
    } catch (const JsError&) {
        threw = true;
    }
    NM_CHECK(threw);
}

void test_copy_texture_copies_matching_targets() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    backend.createTexture(u"src", Value(textureSpec(16, 8, u"rgba16f")));
    backend.createTexture(u"dst", Value(textureSpec(16, 8, u"rgba16f")));
    device.takeLog();
    backend.copyTexture(u"src", u"dst");
    Array log = device.takeLog();
    size_t copies = 0;
    for (const Value& call : log) {
        const Value* kind = call.as_object().find(u"call");
        if (kind && jsv::strict_equals(*kind, Value(u"copyTextureToTexture"))) {
            ++copies;
            const Value* size = call.as_object().find(u"size");
            NM_CHECK(size != nullptr && size->as_array().size() == 3 &&
                     size->as_array()[0].as_number() == 16 && size->as_array()[1].as_number() == 8 &&
                     size->as_array()[2].as_number() == 1);
        }
    }
    NM_CHECK(copies == 1);
}

void test_copy_texture_copies_every_layer_of_a_volume() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    Object source = textureSpec(8, 8, u"r8");
    source.set(u"depth", Value(4.0));
    backend.createTexture3D(u"vol", Value(source));
    Object target = textureSpec(8, 8, u"r8");
    target.set(u"depth", Value(4.0));
    backend.createTexture3D(u"volDst", Value(std::move(target)));
    device.takeLog();
    backend.copyTexture(u"vol", u"volDst");
    const Array log = device.takeLog();
    size_t copies = 0;
    for (const Value& call : log) {
        const Value* kind = call.as_object().find(u"call");
        if (kind && jsv::strict_equals(*kind, Value(u"copyTextureToTexture"))) {
            ++copies;
            const Value* size = call.as_object().find(u"size");
            NM_CHECK(size != nullptr && size->as_array().size() == 3 &&
                     size->as_array()[2].as_number() == 4);
        }
    }
    NM_CHECK(copies == 1);
}

void test_dispatch_resolves_storage_textures_and_surface_writes() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    compileComputeProgram(backend);
    backend.createTexture(u"storage_write", Value(textureSpec(256, 256, u"rgba16f")));
    backend.createTexture(u"surface_write", Value(textureSpec(128, 192, u"rgba16f")));
    FrameState state;
    state.screenWidth = Value(64.0);
    state.screenHeight = Value(64.0);

    Object storageTextures;
    storageTextures.set(u"dst", Value(u"storage_write"));
    Object storagePass;
    storagePass.set(u"id", Value(u"storage_pass"));
    storagePass.set(u"program", Value(u"fill"));
    storagePass.set(u"storageTextures", Value(std::move(storageTextures)));
    checkDispatch(backend, device, Value(std::move(storagePass)), state, 32, 32, 1, "storageTextures target");

    Object outputs;
    outputs.set(u"color", Value(u"global_o7"));
    Object surfacePass;
    surfacePass.set(u"id", Value(u"surface_pass"));
    surfacePass.set(u"program", Value(u"fill"));
    surfacePass.set(u"outputs", Value(std::move(outputs)));
    FrameState written = state;
    written.writeSurfaces.emplace_back(u"global_o7", Value(u"surface_write"));
    checkDispatch(backend, device, Value(std::move(surfacePass)), written, 16, 24, 1, "writeSurfaces target");

    // An outputTex target follows the graph's render surface to its write texture.
    Object outputTexOutputs;
    outputTexOutputs.set(u"color", Value(u"outputTex"));
    Object outputTexPass;
    outputTexPass.set(u"id", Value(u"output_tex_pass"));
    outputTexPass.set(u"program", Value(u"fill"));
    outputTexPass.set(u"outputs", Value(std::move(outputTexOutputs)));
    FrameState rendered = state;
    rendered.renderSurface = Value(u"global_o3");
    rendered.writeSurfaces.emplace_back(u"global_o3", Value(u"surface_write"));
    checkDispatch(backend, device, Value(std::move(outputTexPass)), rendered, 16, 24, 1, "outputTex render surface");
}

void test_copy_texture_rejects_incompatible_volumes() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    Object volume = textureSpec(8, 8, u"r8");
    volume.set(u"depth", Value(4.0));
    backend.createTexture3D(u"vol", Value(volume));
    Object otherVolume = textureSpec(8, 8, u"r8");
    otherVolume.set(u"depth", Value(4.0));
    backend.createTexture3D(u"volDst", Value(std::move(otherVolume)));
    Object deeperDst = textureSpec(8, 8, u"r8");
    deeperDst.set(u"depth", Value(6.0));
    backend.createTexture3D(u"volDeep", Value(std::move(deeperDst)));
    Object fractionalSrc = textureSpec(8, 8, u"r8");
    fractionalSrc.set(u"depth", Value(2.5));
    backend.createTexture3D(u"volFractional", Value(std::move(fractionalSrc)));
    Object fractionalDst = textureSpec(8, 8, u"r8");
    fractionalDst.set(u"depth", Value(2.5));
    backend.createTexture3D(u"volFractionalDst", Value(std::move(fractionalDst)));
    Object widerVolume = textureSpec(16, 8, u"r8");
    widerVolume.set(u"depth", Value(4.0));
    backend.createTexture3D(u"volWide", Value(std::move(widerVolume)));
    Object formatVolume = textureSpec(8, 8, u"rgba16f");
    formatVolume.set(u"depth", Value(4.0));
    backend.createTexture3D(u"volFormat", Value(std::move(formatVolume)));
    Object readOnly = textureSpec(8, 8, u"r8");
    readOnly.set(u"depth", Value(4.0));
    Array readOnlyUsage;
    readOnlyUsage.emplace_back(Value(u"storage"));
    readOnly.set(u"usage", Value(readOnlyUsage));
    backend.createTexture3D(u"volReadOnly", Value(std::move(readOnly)));
    Object writeOnly = textureSpec(8, 8, u"r8");
    writeOnly.set(u"depth", Value(4.0));
    Array writeOnlyUsage;
    writeOnlyUsage.emplace_back(Value(u"sample"));
    writeOnly.set(u"usage", Value(writeOnlyUsage));
    backend.createTexture3D(u"volWriteOnly", Value(std::move(writeOnly)));
    backend.createTexture(u"flat", Value(textureSpec(8, 8, u"r8")));

    const auto copiesFor = [&](const char16_t* src, const char16_t* dst) {
        device.takeLog();
        backend.copyTexture(src, dst);
        const Array log = device.takeLog();
        size_t copies = 0;
        for (const Value& call : log) {
            const Value* kind = call.as_object().find(u"call");
            if (kind && jsv::strict_equals(*kind, Value(u"copyTextureToTexture"))) ++copies;
        }
        return copies;
    };
    // Only one side is 3D.
    NM_CHECK(copiesFor(u"vol", u"flat") == 0);
    NM_CHECK(copiesFor(u"flat", u"volDst") == 0);
    // Unequal depth, unequal extent, non-integer depth, format and usage mismatches.
    NM_CHECK(copiesFor(u"vol", u"volDeep") == 0);
    NM_CHECK(copiesFor(u"vol", u"volWide") == 0);
    NM_CHECK(copiesFor(u"volFractional", u"volFractionalDst") == 0);
    NM_CHECK(copiesFor(u"vol", u"volFormat") == 0);
    NM_CHECK(copiesFor(u"volReadOnly", u"volReadOnly") == 0);
    NM_CHECK(copiesFor(u"vol", u"volWriteOnly") == 0);
    // The matching volume still copies.
    NM_CHECK(copiesFor(u"vol", u"volDst") == 1);
}

void test_render_passes_load_depth_only_without_clear() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    Object spec;
    spec.set(u"wgsl", Value(u"@fragment fn fs() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }"));
    backend.compileProgram(u"mesh", Value(std::move(spec)));
    backend.createTexture(u"target", Value(textureSpec(64, 64, u"rgba16f")));

    Object outputs;
    outputs.set(u"color", Value(u"target"));
    const auto draw = [&](const Value& extra) {
        Object pass;
        pass.set(u"program", Value(u"mesh"));
        pass.set(u"outputs", Value(outputs));
        pass.set(u"drawMode", Value(u"triangles"));
        pass.set(u"count", Value(3.0));
        if (!extra.is_undefined()) {
            for (const JsString& key : extra.as_object().keys()) pass.set(key, *extra.as_object().find(key));
        }
        backend.beginFrame();
        device.takeLog();
        backend.executePass(Value(std::move(pass)), FrameState());
        backend.endFrame();
        const Array log = device.takeLog();
        for (const Value& call : log) {
            const Value* kind = call.as_object().find(u"call");
            if (!kind || !jsv::strict_equals(*kind, Value(u"beginRenderPass"))) continue;
            const Value* depth = call.as_object().find(u"depthStencilAttachment");
            if (!depth) return JsString(u"none");
            const Value* loadOp = depth->as_object().find(u"depthLoadOp");
            return loadOp ? loadOp->as_string() : JsString();
        }
        return JsString();
    };
    Object clearTrue;
    clearTrue.set(u"clear", Value(true));
    Object clearFalse;
    clearFalse.set(u"clear", Value(false));
    NM_CHECK(draw(Value()) == JsString(u"clear"));
    NM_CHECK(draw(Value(std::move(clearTrue))) == JsString(u"clear"));
    NM_CHECK(draw(Value(std::move(clearFalse))) == JsString(u"load"));
}

void test_render_pipelines_resolve_target_and_program_formats() {
    RecordingDevice device;
    WebGPUBackend backend(device);
    backend.init();
    // A target the port did not create: no gpuFormat, so the pass reads its
    // format (or the program's) through resolveFormat.
    const auto bareTarget = [&](const char16_t* id, const Value& format, const Value& gpuFormat) {
        const auto source = backend.textureRecord(u"probe");
        TextureRecord record;
        if (source) record = *source;
        record.width = Value(64.0);
        record.height = Value(64.0);
        record.format = format;
        record.gpuFormat = gpuFormat;
        backend.setTexture(id, std::make_shared<TextureRecord>(record));
    };
    backend.createTexture(u"probe", Value(textureSpec(64, 64, u"rgba8")));
    bareTarget(u"short", Value(u"rgba16f"), Value());
    bareTarget(u"bytes", Value(u"rgba8"), Value());
    bareTarget(u"bgra", Value(), Value(u"bgra8unorm"));
    bareTarget(u"bare", Value(), Value());

    int programs = 0;
    const auto pipelineFormat = [&](const Value& outputFormat, const char16_t* texture) {
        device.takeLog();
        Object spec;
        spec.set(u"wgsl", Value(u"@fragment fn fs() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }"));
        if (!outputFormat.is_undefined()) spec.set(u"outputFormat", outputFormat);
        const JsString id = u"format_probe_" + std::u16string(1, char16_t(u'0' + programs++));
        backend.compileProgram(id, Value(std::move(spec)));
        Object outputs;
        outputs.set(u"color", Value(texture));
        Object pass;
        pass.set(u"program", Value(id));
        pass.set(u"outputs", Value(std::move(outputs)));
        backend.beginFrame();
        backend.executePass(Value(std::move(pass)), FrameState());
        backend.endFrame();
        const Array log = device.takeLog();
        JsString format;
        for (const Value& call : log) {
            const Value* kind = call.as_object().find(u"call");
            if (!kind || !jsv::strict_equals(*kind, Value(u"createRenderPipeline"))) continue;
            const Value* fragment = call.as_object().find(u"fragment");
            if (!fragment) continue;
            const Value* targets = fragment->as_object().find(u"targets");
            if (!targets || targets->as_array().empty()) continue;
            const Value* value = targets->as_array()[0].as_object().find(u"format");
            if (value) format = value->as_string();
        }
        return format;
    };
    NM_CHECK(pipelineFormat(Value(), u"short") == JsString(u"rgba16float"));
    NM_CHECK(pipelineFormat(Value(), u"bytes") == JsString(u"rgba8unorm"));
    NM_CHECK(pipelineFormat(Value(), u"bgra") == JsString(u"bgra8unorm"));
    NM_CHECK(pipelineFormat(Value(u"rg16f"), u"bare") == JsString(u"rg16float"));
    NM_CHECK(pipelineFormat(Value(), u"bare") == JsString(u"rgba16float"));
}

void test_read_pixels_decodes_each_texture_format() {
    {
        RecordingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        backend.createTexture(u"single", Value(textureSpec(3, 2, u"r8")));
        const Pixels pixels = backend.readPixels(u"single");
        const double buffer = lastBufferHandle(device);
        NM_CHECK(buffer >= 0);
        for (int row = 0; row < 2; ++row) {
            for (int col = 0; col < 3; ++col) {
                const uint8_t red = mappedByte(size_t(row) * 256 + size_t(col), buffer);
                const size_t at = size_t((row * 3 + col) * 4);
                NM_CHECK(pixels.data[at] == red && pixels.data[at + 1] == red && pixels.data[at + 2] == red &&
                         pixels.data[at + 3] == 255);
            }
        }
    }
    {
        RecordingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        backend.createTexture(u"dual", Value(textureSpec(2, 2, u"rg8")));
        const Pixels pixels = backend.readPixels(u"dual");
        const double buffer = lastBufferHandle(device);
        NM_CHECK(buffer >= 0);
        for (int row = 0; row < 2; ++row) {
            for (int col = 0; col < 2; ++col) {
                const size_t source = size_t(row) * 256 + size_t(col) * 2;
                const size_t at = size_t((row * 2 + col) * 4);
                NM_CHECK(pixels.data[at] == mappedByte(source, buffer));
                NM_CHECK(pixels.data[at + 1] == mappedByte(source + 1, buffer));
                NM_CHECK(pixels.data[at + 2] == 0 && pixels.data[at + 3] == 255);
            }
        }
    }
    {
        // Single-channel float formats: the sample goes into R, G and B, and
        // alpha stays opaque.
        const char16_t* formats[] = {u"r32float", u"r16float"};
        for (const char16_t* format : formats) {
            RecordingDevice device;
            WebGPUBackend backend(device);
            backend.init();
            backend.createTexture(u"gray", Value(textureSpec(3, 1, format)));
            const Pixels pixels = backend.readPixels(u"gray");
            NM_CHECK(lastBufferHandle(device) >= 0);
            for (int col = 0; col < 3; ++col) {
                const size_t at = size_t(col) * 4;
                NM_CHECK(pixels.data[at] == pixels.data[at + 1] && pixels.data[at + 1] == pixels.data[at + 2]);
                NM_CHECK(pixels.data[at + 3] == 255);
            }
        }
    }
    {
        RecordingDevice device;
        WebGPUBackend backend(device);
        backend.init();
        backend.createTexture(u"bgra", Value(textureSpec(2, 1, u"bgra8unorm")));
        const Pixels pixels = backend.readPixels(u"bgra");
        const double buffer = lastBufferHandle(device);
        NM_CHECK(buffer >= 0);
        for (int col = 0; col < 2; ++col) {
            const size_t source = size_t(col) * 4;
            NM_CHECK(pixels.data[size_t(col) * 4] == mappedByte(source + 2, buffer));
            NM_CHECK(pixels.data[size_t(col) * 4 + 1] == mappedByte(source + 1, buffer));
            NM_CHECK(pixels.data[size_t(col) * 4 + 2] == mappedByte(source, buffer));
            NM_CHECK(pixels.data[size_t(col) * 4 + 3] == mappedByte(source + 3, buffer));
        }
    }
}

}  // namespace

int main() {
    test_render_outputs_and_explicit_sizes_win();
    test_dispatch_counts_every_volume_layer_and_any_output();
    test_falls_back_to_the_screen_and_refuses_an_unresolved_dispatch();
    test_copy_texture_copies_matching_targets();
    test_copy_texture_copies_every_layer_of_a_volume();
    test_dispatch_resolves_storage_textures_and_surface_writes();
    test_copy_texture_rejects_incompatible_volumes();
    test_render_passes_load_depth_only_without_clear();
    test_render_pipelines_resolve_target_and_program_formats();
    test_read_pixels_decodes_each_texture_format();
    std::printf("backend target tests passed\n");
    return 0;
}
