#include "gpu/backend/backend.h"

#include "core/catalog/catalog.h"
#include "core/edit/jsv.h"
#include "core/value/js_math.h"
#include "core/value/json.h"
#include "gpu/wgsl/jsre.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace libnoisemaker::backend {

namespace {

// The runtime's own shaders (tools/catalog/extract-runtime-shaders.mjs).
const Value& runtimeShaders() {
    static const Value shaders = [] {
        const CatalogFile* file = catalog_find("runtime/shaders.json");
        if (!file) throw std::runtime_error("catalog has no runtime/shaders.json");
        return json::parse(file->bytes);
    }();
    return shaders;
}
JsString runtimeShader(const char16_t* name) { return jsv::member(runtimeShaders(), name).as_string(); }

bool startsWith(const JsString& text, const char16_t* prefix) { return text.rfind(prefix, 0) == 0; }
bool contains(const JsString& text, const char16_t* part) { return text.find(part) != JsString::npos; }

// texId.replace(/(?:_chain_\d+|_id_.+)$/, '')
JsString unscoped(const JsString& id) {
    const size_t idMarker = id.find(u"_id_");
    if (idMarker != JsString::npos && idMarker + 4 < id.size()) {
        return id.substr(0, idMarker);
    }
    size_t end = id.size();
    while (end > 0 && id[end - 1] >= u'0' && id[end - 1] <= u'9') --end;
    if (end == id.size()) return id;
    const JsString marker = u"_chain_";
    if (end < marker.size() || id.compare(end - marker.size(), marker.size(), marker) != 0) return id;
    return id.substr(0, end - marker.size());
}

// parseInt(text, 10) for the identifier characters of a binding name.
double parseLeadingDigits(const JsString& text) {
    size_t end = 0;
    while (end < text.size() && text[end] >= u'0' && text[end] <= u'9') ++end;
    if (end == 0) return std::nan("");
    return jsv::to_number(Value(text.substr(0, end)));
}

// mipLevelCount(width, height) in webgpu.js.
double mipLevelCount(const Value& width, const Value& height) {
    const double w = std::floor(jsv::to_number(width));
    const double h = std::floor(jsv::to_number(height));
    if (std::isnan(w) || std::isnan(h)) return std::nan("");
    const double maxDim = std::max({1.0, w, h});
    return std::max(1.0, std::floor(std::log2(maxDim)) + 1);
}

Extent3D extent(const Value& width, const Value& height, const Value& depth = Value(1.0)) {
    return Extent3D{jsv::to_number(width), jsv::to_number(height), jsv::to_number(depth)};
}

JsString asciiLower(const JsString& text) {
    JsString out = text;
    for (char16_t& c : out) {
        if (c > 0x7F) throw JsError(u"Error", u"a blend factor with non-ASCII letters is outside the port");
        if (c >= u'A' && c <= u'Z') c = char16_t(c + 32);
    }
    return out;
}

bool isStructUniform(const JsString& typeDecl) {
    return !typeDecl.empty() && !contains(typeDecl, u"<") && typeDecl != u"f32" && typeDecl != u"i32" &&
           typeDecl != u"u32" && typeDecl != u"bool" && !startsWith(typeDecl, u"vec") && !startsWith(typeDecl, u"mat");
}

// A bound uniform's value as createBindGroup's getUniform finds it.
Value uniformValue(const Value& pass, const FrameState& state, const JsString& name) {
    const Value uniforms = jsv::member(pass, u"uniforms");
    if (jsv::truthy(uniforms) && jsv::in_operator(Value(name), uniforms)) return jsv::get(uniforms, name);
    if (jsv::truthy(state.globalUniforms) && jsv::in_operator(Value(name), state.globalUniforms)) {
        return jsv::get(state.globalUniforms, name);
    }
    return Value();
}

// The default createBindGroup gives a missing or unusable plain uniform.
Value defaultUniform(const JsString& typeDecl) {
    if (typeDecl == u"i32" || typeDecl == u"u32") return Value(0.0);
    if (startsWith(typeDecl, u"vec2")) return Value(Array(2, Value(0.0)));
    if (startsWith(typeDecl, u"vec3")) return Value(Array(3, Value(0.0)));
    if (startsWith(typeDecl, u"vec4")) return Value(Array(4, Value(0.0)));
    if (startsWith(typeDecl, u"array<")) {
        static const jsre::Regex arrayDecl(u"^array<\\s*([^,>]+(?:<[^>]+>)?)\\s*,\\s*(\\d+)\\s*>");
        const auto m = arrayDecl.exec(typeDecl);
        if (!m) return Value(0.0);
        JsString elemType = m->str(typeDecl, 1);
        while (!elemType.empty() && (elemType.back() == u' ' || elemType.back() == u'\t' || elemType.back() == u'\n')) elemType.pop_back();
        const double count = jsv::to_number(Value(m->str(typeDecl, 2)));
        double stride = 16;
        if (elemType == u"f32" || elemType == u"i32" || elemType == u"u32") stride = 4;
        else if (startsWith(elemType, u"vec2")) stride = 8;
        else if (startsWith(elemType, u"vec3") || startsWith(elemType, u"vec4")) stride = 16;
        const double length = count * stride / 4;
        if (length > 1e8) throw JsError(u"RangeError", u"Invalid array length");
        return Value(Array(size_t(length), Value(0.0)));
    }
    if (startsWith(typeDecl, u"mat3")) {
        return Value(Array{Value(1.0), Value(0.0), Value(0.0), Value(0.0), Value(1.0), Value(0.0), Value(0.0), Value(0.0), Value(1.0)});
    }
    return Value(0.0);
}

}  // namespace

namespace {
// Backend's capabilities ({isMobile, floatBlend, floatLinear, colorBufferFloat,
// maxDrawBuffers, maxTextureSize, maxColorBytesPerSample, maxStateSize}).
Value capabilitiesValue(double maxTextureSize, double maxColorBytesPerSample) {
    Object capabilities;
    capabilities.set(u"isMobile", Value(false));
    capabilities.set(u"floatBlend", Value(true));
    capabilities.set(u"floatLinear", Value(true));
    capabilities.set(u"colorBufferFloat", Value(true));
    capabilities.set(u"maxDrawBuffers", Value(8.0));
    capabilities.set(u"maxTextureSize", Value(maxTextureSize));
    capabilities.set(u"maxColorBytesPerSample", Value(maxColorBytesPerSample));
    capabilities.set(u"maxStateSize", Value(2048.0));
    return Value(std::move(capabilities));
}

struct HandleGuard {
    Device& device;
    Handle handle = 0;

    HandleGuard(Device& target, Handle value) noexcept : device(target), handle(value) {}
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
    ~HandleGuard() {
        if (handle) device.release(handle);
    }
    void disarm() noexcept { handle = 0; }
};

// Keep the previous binding alive until the new view and upload succeed.
// The record owns the handles. An incomplete upload also destroys the texture.
struct PendingTexture {
    Device& device;
    std::shared_ptr<TextureRecord> record;
    explicit PendingTexture(Device& owner) : device(owner) {}
    PendingTexture(const PendingTexture&) = delete;
    PendingTexture& operator=(const PendingTexture&) = delete;
    ~PendingTexture() {
        if (record && record->handle) {
            try { device.destroyTexture(record->handle); } catch (...) {}
        }
    }
};

struct TempBufferGuard {
    Device& device;
    Handle handle = 0;
    bool mapped = false;
    bool destroyed = false;

    TempBufferGuard(Device& target, Handle value) noexcept : device(target), handle(value) {}
    TempBufferGuard(const TempBufferGuard&) = delete;
    TempBufferGuard& operator=(const TempBufferGuard&) = delete;
    ~TempBufferGuard() {
        if (!handle) return;
        if (mapped) {
            try {
                device.unmap(handle);
            } catch (...) {
            }
        }
        if (!destroyed) {
            try {
                device.destroyBuffer(handle);
            } catch (...) {
            }
        }
        device.release(handle);
    }
    void disarm() noexcept { handle = 0; }
};

}  // namespace

// The base class's capabilities until init() reads the device's limits.
WebGPUBackend::WebGPUBackend(Device& device)
    : device_(device), releaser_(std::make_shared<Device*>(&device)), capabilities_(capabilitiesValue(4096, 64)) {}

WebGPUBackend::~WebGPUBackend() {
    auto release = [&](Handle& handle) noexcept {
        if (handle) {
            device_.release(handle);
            handle = 0;
        }
    };
    release(commandEncoder_);
    for (const auto& [name, handle] : samplers_) {
        (void)name;
        if (handle) device_.release(handle);
    }
    samplers_.clear();
    release(dummyTextureView_);
    release(dummyTexture_);
    release(defaultVertexModule_);
    for (const Buffer& buffer : activeUniformBuffers_) if (buffer.handle) device_.release(buffer.handle);
    activeUniformBuffers_.clear();
    for (const Buffer& buffer : uniformBufferPool_) if (buffer.handle) device_.release(buffer.handle);
    uniformBufferPool_.clear();
    for (const auto& [name, buffer] : storageBuffers_) {
        (void)name;
        if (buffer.handle) device_.release(buffer.handle);
    }
    storageBuffers_.clear();
    for (const Buffer& buffer : retiredStorageBuffers_) if (buffer.handle) device_.release(buffer.handle);
    retiredStorageBuffers_.clear();
    for (const auto& batch : pendingRetiredStorageBuffers_) {
        for (const Buffer& buffer : *batch) if (buffer.handle) device_.release(buffer.handle);
        batch->clear();
    }
    pendingRetiredStorageBuffers_.clear();
    for (const auto& [key, view] : fallbackStorageViews_) {
        (void)key;
        if (view) device_.release(view);
    }
    fallbackStorageViews_.clear();
    for (Handle texture : fallbackStorageTextures_) if (texture) device_.release(texture);
    fallbackStorageTextures_.clear();
    for (const auto& [key, pipeline] : bufferToTexturePipelines_) {
        (void)key;
        if (pipeline) device_.release(pipeline);
    }
    bufferToTexturePipelines_.clear();
    for (Handle module : bufferToTextureModules_) if (module) device_.release(module);
    bufferToTextureModules_.clear();
    for (const auto& [key, pipeline] : resamplePipelines_) {
        (void)key;
        if (pipeline) device_.release(pipeline);
    }
    resamplePipelines_.clear();
    release(resampleModule_);
}

// The reference returns '' for "global_", which every caller treats as no
// name; so does nullopt here.
std::optional<JsString> WebGPUBackend::parseGlobalName(const Value& texId) {
    if (!texId.is_string()) return std::nullopt;
    const JsString& id = texId.as_string();
    if (startsWith(id, u"global_")) return id.size() > 7 ? std::optional<JsString>(id.substr(7)) : std::nullopt;
    if (startsWith(id, u"global") && id.size() > 6) {
        const char16_t first = id[6];
        if ((first >= u'A' && first <= u'Z') || (first >= u'0' && first <= u'9')) {
            JsString name = id.substr(6);
            if (first >= u'A' && first <= u'Z') name[0] = char16_t(first + 32);
            return name;
        }
    }
    return std::nullopt;
}

void WebGPUBackend::init() {
    // detectMobile() is false off a mobile browser; `limit || fallback`.
    const auto orElse = [](double limit, double fallback) { return limit == 0 || std::isnan(limit) ? fallback : limit; };
    capabilities_ = capabilitiesValue(orElse(device_.maxTextureDimension2D(), 8192),
                                      orElse(device_.maxColorAttachmentBytesPerSample(), 32));

    SamplerDescriptor linear;
    linear.minFilter = u"linear";
    linear.magFilter = u"linear";
    samplers_.emplace_back(u"default", device_.createSampler(linear));
    SamplerDescriptor nearest;
    samplers_.emplace_back(u"nearest", device_.createSampler(nearest));
    SamplerDescriptor repeat = linear;
    repeat.addressModeU = u"repeat";
    repeat.addressModeV = u"repeat";
    samplers_.emplace_back(u"repeat", device_.createSampler(repeat));
    SamplerDescriptor mipmap = linear;
    mipmap.mipmapFilter = u"linear";
    samplers_.emplace_back(u"mipmap", device_.createSampler(mipmap));

    TextureDescriptor dummy;
    dummy.size = Extent3D{1, 1, 1};
    dummy.format = u"rgba8unorm";
    dummy.usage = TextureUsage::TextureBinding | TextureUsage::CopyDst;
    const Handle dummyTexture = device_.createTexture(dummy);
    dummyTexture_ = dummyTexture;
    TexelCopyBufferLayout layout;
    layout.bytesPerRow = 4;
    device_.writeTexture(TexelCopyTextureInfo{dummyTexture}, std::vector<uint8_t>{0, 0, 0, 0}, layout, Extent3D{1, 1, 1});
    dummyTextureView_ = device_.createView(dummyTexture, {});
}

Handle WebGPUBackend::sampler(const Value& type) const {
    if (type.is_string()) {
        for (const auto& [name, handle] : samplers_) if (name == type.as_string()) return handle;
    }
    for (const auto& [name, handle] : samplers_) if (name == u"default") return handle;
    return 0;
}

Value WebGPUBackend::resolveFormat(const Value& format) const {
    static const Value formats = [] {
        Object table;
        const char16_t* pairs[][2] = {
            {u"rgba8", u"rgba8unorm"}, {u"rgba16f", u"rgba16float"}, {u"rgba32f", u"rgba32float"},
            {u"r8", u"r8unorm"}, {u"r16f", u"r16float"}, {u"r32f", u"r32float"}, {u"rg8", u"rg8unorm"},
            {u"rg16f", u"rg16float"}, {u"rg32f", u"rg32float"}, {u"rgba8unorm", u"rgba8unorm"},
            {u"rgba16float", u"rgba16float"}, {u"rgba32float", u"rgba32float"}, {u"r8unorm", u"r8unorm"},
            {u"r16float", u"r16float"}, {u"r32float", u"r32float"}, {u"bgra8unorm", u"bgra8unorm"}};
        for (const auto& pair : pairs) table.set(pair[0], Value(pair[1]));
        return Value(std::move(table));
    }();
    const Value mapped = jsv::member(formats, jsv::to_property_key(format));
    if (jsv::truthy(mapped)) return mapped;
    if (jsv::truthy(format)) return format;
    return Value(u"rgba8unorm");
}

uint32_t WebGPUBackend::resolveUsage(const Value& usageArray) const {
    uint32_t usage = 0;
    for (const Value& u : jsv::iterate(usageArray, u"usageArray")) {
        if (!u.is_string()) continue;
        const JsString& name = u.as_string();
        if (name == u"render") usage |= TextureUsage::RenderAttachment;
        else if (name == u"sample") usage |= TextureUsage::TextureBinding;
        else if (name == u"storage") usage |= TextureUsage::StorageBinding;
        else if (name == u"copySrc") usage |= TextureUsage::CopySrc;
        else if (name == u"copyDst") usage |= TextureUsage::CopyDst;
    }
    return usage;
}

void WebGPUBackend::createTexture(const JsString& id, const Value& spec) {
    const Value format = resolveFormat(jsv::get(spec, u"format"));
    const Value specUsage = jsv::get(spec, u"usage");
    const uint32_t usage = resolveUsage(jsv::truthy(specUsage) ? specUsage
        : Value(Array{Value(u"render"), Value(u"sample"), Value(u"copySrc"), Value(u"copyDst")}));
    const double mipLevels = jsv::truthy(jsv::get(spec, u"mipmaps"))
        ? mipLevelCount(jsv::get(spec, u"width"), jsv::get(spec, u"height")) : 1;

    TextureDescriptor descriptor;
    descriptor.size = extent(jsv::get(spec, u"width"), jsv::get(spec, u"height"));
    descriptor.format = jsv::to_string(format);
    descriptor.mipLevelCount = mipLevels;
    descriptor.usage = usage;
    PendingTexture staged(device_);
    auto& record = staged.record;
    record = ownRecord(TextureRecord{});
    record->handle = device_.createTexture(descriptor);
    record->view = device_.createView(record->handle, {});
    for (double level = 0; level < mipLevels; ++level) {
        TextureViewDescriptor single;
        single.baseMipLevel = level;
        single.mipLevelCount = 1;
        HandleGuard mipGuard(device_, device_.createView(record->handle, single));
        record->mipViews.push_back(mipGuard.handle);
        mipGuard.disarm();
    }
    if (!record->mipViews.empty()) record->renderView = record->mipViews[0];
    record->width = jsv::get(spec, u"width");
    record->height = jsv::get(spec, u"height");
    record->format = jsv::get(spec, u"format");
    record->gpuFormat = format;
    record->usage = usage;
    record->mipmaps = mipLevels > 1;
    record->mipLevels = mipLevels;
    record->persistent = jsv::truthy(jsv::get(spec, u"persistent"));
    record->topDown = jsv::strict_equals(jsv::get(spec, u"rowOrder"), Value(u"top-down"));
    const auto previous = textureRecord(id);
    setTexture(id, std::move(record));
    if (previous) device_.destroyTexture(previous->handle);
}

void WebGPUBackend::createTexture3D(const JsString& id, const Value& spec) {
    const Value format = resolveFormat(jsv::get(spec, u"format"));
    const Value specUsage = jsv::get(spec, u"usage");
    const uint32_t usage = resolveUsage(jsv::truthy(specUsage) ? specUsage
        : Value(Array{Value(u"storage"), Value(u"sample"), Value(u"copySrc"), Value(u"copyDst")}));
    TextureDescriptor descriptor;
    descriptor.size = extent(jsv::get(spec, u"width"), jsv::get(spec, u"height"), jsv::get(spec, u"depth"));
    descriptor.dimension = u"3d";
    descriptor.format = jsv::to_string(format);
    descriptor.usage = usage;
    PendingTexture staged(device_);
    auto& record = staged.record;
    record = ownRecord(TextureRecord{});
    record->handle = device_.createTexture(descriptor);
    TextureViewDescriptor view;
    view.dimension = u"3d";
    record->view = device_.createView(record->handle, view);
    record->width = jsv::get(spec, u"width");
    record->height = jsv::get(spec, u"height");
    record->depth = jsv::get(spec, u"depth");
    record->format = jsv::get(spec, u"format");
    record->gpuFormat = format;
    record->usage = usage;
    record->is3D = true;
    const Value filter = jsv::get(spec, u"filter");
    record->filter = jsv::truthy(filter) ? filter : Value(u"linear");
    const auto previous = textureRecord(id);
    setTexture(id, std::move(record));
    if (previous) device_.destroyTexture(previous->handle);
}

void WebGPUBackend::destroyTexture(const JsString& id) {
    const auto it = textures_.find(id);
    if (it == textures_.end()) return;
    device_.destroyTexture(it->second->handle);
    removeTextureAlias(id);
}

void WebGPUBackend::removeTextureAlias(const JsString& id) {
    if (!textures_.erase(id)) return;
    textureOrder_.erase(std::find(textureOrder_.begin(), textureOrder_.end(), id));
}

// A record that releases its texture, views and mip bind groups when its
// last owner (an id here, a pipeline structure or a local) drops it, as the
// reference's garbage collector may then take them.
std::shared_ptr<TextureRecord> WebGPUBackend::ownRecord(TextureRecord record) {
    std::weak_ptr<Device*> releaser = releaser_;
    return std::shared_ptr<TextureRecord>(new TextureRecord(std::move(record)), [releaser](TextureRecord* owned) {
        if (const std::shared_ptr<Device*> device = releaser.lock()) {
            // Each object once, with no allocation: renderView is
            // mipViews[0] when the texture has mips.
            const auto isMipView = [&](Handle view) {
                return std::find(owned->mipViews.begin(), owned->mipViews.end(), view) != owned->mipViews.end();
            };
            for (const Handle group : owned->mipBindGroups) if (group) (*device)->release(group);
            for (const Handle view : owned->mipViews) if (view) (*device)->release(view);
            if (owned->renderView && *owned->renderView && !isMipView(*owned->renderView) && *owned->renderView != owned->view) {
                (*device)->release(*owned->renderView);
            }
            if (owned->view && !isMipView(owned->view)) (*device)->release(owned->view);
            if (owned->handle) (*device)->release(owned->handle);
        }
        delete owned;
    });
}

void WebGPUBackend::setTexture(const JsString& id, std::shared_ptr<TextureRecord> record) {
    auto [it, inserted] = textures_.insert_or_assign(id, std::move(record));
    (void)it;
    if (inserted) textureOrder_.push_back(id);
}

std::shared_ptr<TextureRecord> WebGPUBackend::textureRecord(const JsString& id) const {
    const auto it = textures_.find(id);
    return it == textures_.end() ? nullptr : it->second;
}

void WebGPUBackend::createCubeTexture(const JsString& id, const Value& size) {
    TextureDescriptor descriptor;
    descriptor.size = extent(size, size, Value(6.0));
    descriptor.format = u"rgba8unorm";
    descriptor.usage = TextureUsage::TextureBinding | TextureUsage::CopyDst;
    std::shared_ptr<TextureRecord> record = ownRecord(TextureRecord{});
    record->handle = device_.createTexture(descriptor);
    TextureViewDescriptor view;
    view.dimension = u"cube";
    record->view = device_.createView(record->handle, view);
    record->width = size;
    record->height = size;
    record->format = Value(u"rgba8");
    record->gpuFormat = Value(u"rgba8unorm");
    record->cube = true;
    setTexture(id, std::move(record));
}

void WebGPUBackend::uploadDataTexture(const JsString& id, const std::vector<float>& data, const Value& width,
                                      const Value& height) {
    const auto current = textureRecord(id);
    if (current && jsv::strict_equals(current->width, width) && jsv::strict_equals(current->height, height)) {
        writeTextureRows(current->handle, data, width, height, 16);
        return;
    }
    TextureDescriptor descriptor;
    descriptor.size = extent(width, height);
    descriptor.format = u"rgba32float";
    descriptor.usage = TextureUsage::TextureBinding | TextureUsage::CopyDst;
    PendingTexture staged(device_);
    auto& record = staged.record;
    record = ownRecord(TextureRecord{});
    record->handle = device_.createTexture(descriptor);
    record->width = width;
    record->height = height;
    record->format = Value(u"rgba32float");
    record->gpuFormat = record->format;
    record->usage = descriptor.usage;
    record->view = device_.createView(record->handle, {});
    writeTextureRows(record->handle, data, width, height, 16);
    if (current) device_.destroyTexture(current->handle);
    setTexture(id, std::move(record));
}

const TextureRecord* WebGPUBackend::texture(const JsString& id) const {
    const auto it = textures_.find(id);
    return it == textures_.end() ? nullptr : it->second.get();
}

const TextureRecord* WebGPUBackend::textureFor(const Value& texId) const {
    return texId.is_string() ? texture(texId.as_string()) : nullptr;
}

// this.textures.get(texId) || (typeof texId === 'string' ? this.textures.get(unscoped) : null)
const TextureRecord* WebGPUBackend::textureOrUnscoped(const Value& texId) const {
    if (const TextureRecord* record = textureFor(texId)) return record;
    return texId.is_string() ? texture(unscoped(texId.as_string())) : nullptr;
}

const ProgramInfo* WebGPUBackend::program(const JsString& id) const {
    const auto it = programs_.find(id);
    return it == programs_.end() ? nullptr : &it->second;
}

// The pipeline's restorePrograms: the backend gets back the programs it held
// before a compile that failed. Replacing programs_ drops every entry not
// shared with accepted, and each dropped entry's ownedHandles deleter releases
// its device objects once its last owner is gone.
std::shared_ptr<std::vector<Handle>> WebGPUBackend::ownProgram() {
    std::weak_ptr<Device*> releaser = releaser_;
    return std::shared_ptr<std::vector<Handle>>(new std::vector<Handle>(), [releaser](std::vector<Handle>* owned) {
        if (const std::shared_ptr<Device*> device = releaser.lock()) {
            for (const Handle handle : *owned) {
                if (handle) (*device)->release(handle);
            }
        }
        delete owned;
    });
}

void WebGPUBackend::trackProgramHandle(ProgramInfo& program, Handle handle) {
    if (!handle || handle == defaultVertexModule_ || !program.ownedHandles) return;
    if (std::find(program.ownedHandles->begin(), program.ownedHandles->end(), handle) != program.ownedHandles->end()) {
        return;
    }
    try {
        program.ownedHandles->push_back(handle);
    } catch (...) {
        device_.release(handle);
        throw;
    }
}

void WebGPUBackend::restorePrograms(std::unordered_map<JsString, ProgramInfo> accepted) {
    programs_ = std::move(accepted);
}

namespace {
double jsMax(double a, double b) { return std::isnan(a) || std::isnan(b) ? std::nan("") : std::max(a, b); }
const Value* lookup(const std::vector<std::pair<JsString, Value>>& entries, const JsString& key) {
    for (const auto& [name, value] : entries) if (name == key) return &value;
    return nullptr;
}
JsString entryPointName(const Value& value) { return jsv::to_string(value); }
}  // namespace

Handle WebGPUBackend::defaultVertexModule() {
    if (!defaultVertexModule_) defaultVertexModule_ = device_.createShaderModule(runtimeShader(u"defaultVertex"));
    return defaultVertexModule_;
}

std::optional<BlendState> WebGPUBackend::resolveBlendState(const Value& blend) const {
    if (!jsv::truthy(blend)) return std::nullopt;
    BlendState state;
    state.color = BlendComponent{u"add", u"one", u"one"};
    state.alpha = state.color;
    if (blend.is_array()) {
        auto toFactor = [](const Value& factor) -> JsString {
            if (!factor.is_string()) return {};
            JsString lower = asciiLower(factor.as_string());
            for (char16_t& c : lower) if (c == u'_') c = u'-';
            return lower;
        };
        const Array& factors = blend.as_array();
        const JsString src = toFactor(factors.size() > 0 ? factors[0] : Value());
        const JsString dst = toFactor(factors.size() > 1 ? factors[1] : Value());
        state.color.srcFactor = src.empty() ? u"one" : src;
        state.color.dstFactor = dst.empty() ? u"one" : dst;
        state.alpha = state.color;
    }
    return state;
}

const ProgramInfo& WebGPUBackend::compileProgram(const JsString& id, const Value& spec, bool allowIncludes) {
    // resolveWGSLSource
    Value source = jsv::get(spec, u"wgsl");
    for (const auto* key : {u"source", u"fragment"}) {
        if (jsv::truthy(source)) break;
        const auto candidate = jsv::get(spec, key);
        if (candidate.is_string()) {
            static const jsre::Regex glsl(u"(?:^|[\\n\\r\u2028\u2029])[ \\t]*#[ \\t]*version\\b|\\bvoid\\s+main\\s*\\(");
            if (glsl.test(wgsl::stripComments(candidate.as_string()))) continue;
        }
        source = candidate;
    }
    if (jsv::truthy(source) && !source.is_string()) {
        throw JsError(u"TypeError", u"source.indexOf is not a function");
    }
    if (!jsv::truthy(source)) {
        if (jsv::get(spec, u"fragment").is_array()) {
            throw JsError(u"TypeError", u"a program source other than a string is outside the port");
        }
        JsString keys;
        for (const JsString& key : jsv::keys(spec)) keys += (keys.empty() ? u"" : u", ") + key;
        throw JsError(u"ShaderDiagnostic", u"No WGSL shader source found for program '" + id + u"'. Available keys: " + keys);
    }
    const Value defines = jsv::get(spec, u"defines");
    const wgsl::IncludeResolver resolver = allowIncludes
        ? wgsl::IncludeResolver{}
        : wgsl::IncludeResolver([](const JsString&) { return std::optional<JsString>{}; });
    const JsString expanded = wgsl::preprocessIncludes(jsv::to_string(source), resolver);
    const JsString processed = wgsl::injectDefines(expanded, jsv::truthy(defines) ? defines : Value(Object{}));
    const wgsl::EntryPoints detected = wgsl::detectEntryPoints(processed);
    Object enhanced;
    for (const auto& [key, value] : jsv::entries(spec)) enhanced.set(key, value);
    enhanced.set(u"fragmentEntryPoint", detected.fragment ? Value(*detected.fragment) : jsv::get(spec, u"fragmentEntryPoint"));
    enhanced.set(u"vertexEntryPoint", detected.vertex ? Value(*detected.vertex) : jsv::get(spec, u"vertexEntryPoint"));
    enhanced.set(u"computeEntryPoint", detected.compute ? Value(*detected.compute) : jsv::get(spec, u"computeEntryPoint"));
    const Value enhancedSpec(std::move(enhanced));
    if (detected.compute && !detected.fragment) return compileComputeProgram(id, processed, enhancedSpec);
    return compileRenderProgram(id, processed, enhancedSpec);
}

const ProgramInfo& WebGPUBackend::compileComputeProgram(const JsString& id, const JsString& source, const Value& spec) {
    ProgramInfo info;
    info.ownedHandles = ownProgram();
    info.isCompute = true;
    info.module = device_.createShaderModule(source);
    trackProgramHandle(info, info.module);
    if (const auto errors = device_.compilationErrors(info.module); !errors.empty()) {
        throw JsError(u"ShaderDiagnostic", errors.front());
    }
    info.bindings = wgsl::parseShaderBindings(source);
    info.entryPoints = wgsl::computeEntryPoints(source);
    info.entryPointBindings = wgsl::parseEntryPointBindings(source, info.bindings);
    Value defaultEntryPoint = jsv::get(spec, u"computeEntryPoint");
    if (!jsv::truthy(defaultEntryPoint)) {
        defaultEntryPoint = !info.entryPoints.empty() && !info.entryPoints[0].empty() ? Value(info.entryPoints[0]) : Value(u"main");
    }
    info.entryPoint = entryPointName(defaultEntryPoint);
    info.pipeline = device_.createComputePipeline(ComputePipelineDescriptor{info.module, info.entryPoint});
    trackProgramHandle(info, info.pipeline);
    info.pipelines.emplace_back(info.entryPoint, info.pipeline);
    info.samplerTextureNames = wgsl::parseSamplerTextureUses(source);
    info.hasReflectedBindings = true;
    info.uniforms = ProgramUniforms::fromSource(source, jsv::get(spec, u"uniformLayout"));
    programs_[id] = std::move(info);
    return programs_[id];
}

const ProgramInfo& WebGPUBackend::compileRenderProgram(const JsString& id, const JsString& source, const Value& spec) {
    ProgramInfo info;
    info.ownedHandles = ownProgram();
    info.bindings = wgsl::parseShaderBindings(source);
    info.hasReflectedBindings = true;
    const bool hasVertex = wgsl::detectEntryPoints(source).vertex.has_value();
    const Handle mainModule = device_.createShaderModule(source);
    trackProgramHandle(info, mainModule);
    if (const auto errors = device_.compilationErrors(mainModule); !errors.empty()) {
        throw JsError(u"ShaderDiagnostic", errors.front());
    }
    const JsString defaultVertexEntry = runtimeShader(u"defaultVertexEntryPoint");
    JsString vertexSource;
    info.fragmentModule = mainModule;
    Value vertexWgsl = jsv::get(spec, u"vertexWGSL");
    if (!jsv::truthy(vertexWgsl)) vertexWgsl = jsv::get(spec, u"vertexWgsl");
    const Value vertexEntry = jsv::get(spec, u"vertexEntryPoint");
    if (jsv::truthy(vertexWgsl)) {
        vertexSource = jsv::to_string(vertexWgsl);
        info.vertexModule = device_.createShaderModule(vertexSource);
        trackProgramHandle(info, info.vertexModule);
        if (const auto errors = device_.compilationErrors(info.vertexModule); !errors.empty()) {
            throw JsError(u"ShaderDiagnostic", errors.front());
        }
        info.vertexEntryPoint = jsv::truthy(vertexEntry) ? entryPointName(vertexEntry) : defaultVertexEntry;
        const std::vector<wgsl::Binding> vertexBindings = wgsl::parseShaderBindings(vertexSource);
        if (!vertexBindings.empty()) {
            // Merge, keeping the fragment's binding for a group and index both use.
            auto key = [](const wgsl::Binding& b) { return jsv::to_string(Value(b.group)) + u":" + jsv::to_string(Value(b.binding)); };
            std::vector<JsString> existing;
            for (const auto& b : info.bindings) existing.push_back(key(b));
            for (const auto& b : vertexBindings) {
                if (std::find(existing.begin(), existing.end(), key(b)) == existing.end()) info.bindings.push_back(b);
            }
            std::stable_sort(info.bindings.begin(), info.bindings.end(), [](const wgsl::Binding& a, const wgsl::Binding& b) {
                if (a.group != b.group) return a.group - b.group < 0;
                return a.binding - b.binding < 0;
            });
        }
    } else if (hasVertex) {
        info.vertexModule = mainModule;
        info.vertexEntryPoint = jsv::truthy(vertexEntry) ? entryPointName(vertexEntry) : defaultVertexEntry;
    } else {
        info.vertexModule = defaultVertexModule();
        info.vertexEntryPoint = defaultVertexEntry;
    }
    Value fragmentEntry = jsv::get(spec, u"fragmentEntryPoint");
    if (!jsv::truthy(fragmentEntry)) fragmentEntry = jsv::get(spec, u"entryPoint");
    info.fragmentEntryPoint = jsv::truthy(fragmentEntry) ? entryPointName(fragmentEntry) : runtimeShader(u"defaultFragmentEntryPoint");
    const Value outputFormatSpec = jsv::get(spec, u"outputFormat");
    info.outputFormat = resolveFormat(jsv::truthy(outputFormatSpec) ? outputFormatSpec : Value(u"rgba16float"));
    const Value topology = jsv::get(spec, u"topology");
    const Value blend = jsv::get(spec, u"blend");
    info.module = info.fragmentModule;
    info.fragmentOutputCount = wgsl::countFragmentOutputs(source, info.fragmentEntryPoint);
    // A program with several color outputs builds its pipeline with the
    // attachment formats of the first MRT pass that uses it.
    if (info.fragmentOutputCount <= 1) {
        RenderPipelineDescriptor descriptor;
        descriptor.vertexModule = info.vertexModule;
        descriptor.vertexEntryPoint = info.vertexEntryPoint;
        descriptor.fragmentModule = info.fragmentModule;
        descriptor.fragmentEntryPoint = info.fragmentEntryPoint;
        descriptor.targets.push_back(ColorTargetState{jsv::to_string(info.outputFormat), resolveBlendState(blend)});
        const JsString topoKey = jsv::truthy(topology) ? jsv::to_string(topology) : JsString(u"triangle-list");
        descriptor.topology = topoKey;
        info.pipeline = device_.createRenderPipeline(descriptor);
        trackProgramHandle(info, info.pipeline);

        const JsString blendKey = jsv::truthy(blend) ? utf8_to_js(json::stringify(blend)) : JsString(u"noblend");
        const JsString formatKey = jsv::truthy(info.outputFormat) ? jsv::to_string(info.outputFormat) : JsString(u"rgba16float");
        info.pipelineCache.emplace_back(topoKey + u"|" + blendKey + u"|" + formatKey, info.pipeline);
    }

    info.samplerTextureNames = wgsl::parseSamplerTextureUses(source + u"\n" + vertexSource);
    info.uniforms = ProgramUniforms::fromSource(source, jsv::get(spec, u"uniformLayout"));
    programs_[id] = std::move(info);
    return programs_[id];
}

void WebGPUBackend::beginFrame() {
    while (!activeUniformBuffers_.empty()) {
        uniformBufferPool_.push_back(activeUniformBuffers_.back());
        activeUniformBuffers_.pop_back();
    }
    abortFrame();
    commandEncoder_ = device_.createCommandEncoder();
}

void WebGPUBackend::abortFrame() noexcept {
    if (commandEncoder_) device_.release(std::exchange(commandEncoder_, 0));
}

void WebGPUBackend::endFrame() {
    if (!commandEncoder_) return;
    HandleGuard cmdGuard(device_, device_.finish(commandEncoder_));
    commandEncoder_ = 0;
    device_.submit({cmdGuard.handle});
    cmdGuard.disarm();
    if (!retiredDepthTextures_.empty()) {
        auto retired = std::exchange(retiredDepthTextures_, {});
        std::weak_ptr<Device*> releaser = releaser_;
        // Retire after submitting this encoder too. It can still reference
        // a depth attachment evicted by a later pass in the same frame.
        device_.onSubmittedWorkDone([releaser, retired = std::move(retired)]() mutable {
            if (const auto device = releaser.lock()) {
                for (const auto& texture : retired) (*device)->destroyTexture(texture->handle);
            }
            retired.clear();
        });
    }
    pendingRetiredStorageBuffers_.erase(
        std::remove_if(pendingRetiredStorageBuffers_.begin(), pendingRetiredStorageBuffers_.end(),
                       [](const auto& batch) { return batch->empty(); }),
        pendingRetiredStorageBuffers_.end());
    if (!retiredStorageBuffers_.empty()) {
        auto pending = std::make_shared<std::vector<Buffer>>(retiredStorageBuffers_);
        pendingRetiredStorageBuffers_.push_back(pending);
        retiredStorageBuffers_.clear();
        std::weak_ptr<Device*> releaser = releaser_;
        // Guard against firing after the backend has torn down, matching
        // retiredDepthTextures_ above; ~WebGPUBackend() releases any still-pending
        // handles without destroying them early while GPU work may be in flight.
        device_.onSubmittedWorkDone([releaser, pending = std::move(pending)] {
            if (const auto device = releaser.lock()) {
                for (const Buffer& buffer : *pending) {
                    (*device)->destroyBuffer(buffer.handle);
                    (*device)->release(buffer.handle);
                }
                pending->clear();
            }
        });
    }
}

Value WebGPUBackend::updateTextureFromPixels(const JsString& id, double width, double height,
                                             const std::vector<uint8_t>& rgba, bool flipY) {
    const auto size = [](double w, double h) {
        Object out;
        out.set(u"width", Value(w));
        out.set(u"height", Value(h));
        return Value(std::move(out));
    };
    if (width == 0 || height == 0) return size(0, 0);
    // A canvas's size is whole pixels and getImageData returns all of them.
    const auto whole = [](double v) { return v >= 0 && v <= 65536 && v == std::floor(v); };
    if (!whole(width) || !whole(height) || rgba.size() != size_t(width) * size_t(height) * 4) {
        throw JsError(u"RangeError", u"updateTextureFromPixels: the pixels are not width * height * 4 bytes");
    }
    const auto it = textures_.find(id);
    PendingTexture staged(device_);
    std::shared_ptr<TextureRecord> tex = it == textures_.end() ? nullptr : it->second;
    if (!tex || !jsv::strict_equals(tex->width, Value(width)) || !jsv::strict_equals(tex->height, Value(height))) {
        TextureDescriptor descriptor;
        descriptor.size = Extent3D{width, height, 1};
        descriptor.format = u"rgba8unorm";
        descriptor.usage = TextureUsage::TextureBinding | TextureUsage::CopyDst | TextureUsage::RenderAttachment;
        auto& record = staged.record;
        record = ownRecord(TextureRecord{});
        record->handle = device_.createTexture(descriptor);
        record->view = device_.createView(record->handle, {});
        record->width = Value(width);
        record->height = Value(height);
        record->format = Value(u"rgba8");
        record->gpuFormat = Value(u"rgba8unorm");
        record->isExternal = true;
        record->usage = descriptor.usage;
        tex = record;
    }
    const auto rowBytes = size_t(width * 4);
    std::vector<uint8_t> data = rgba;
    if (flipY) {
        for (size_t row = 0; row < size_t(height); ++row) {
            const size_t from = (size_t(height) - 1 - row) * rowBytes;
            std::copy(rgba.begin() + long(from), rgba.begin() + long(from + rowBytes), data.begin() + long(row * rowBytes));
        }
    }
    device_.writeTexture(TexelCopyTextureInfo{tex->handle}, data, TexelCopyBufferLayout{0, double(rowBytes), height},
                         Extent3D{width, height, 1});
    if (staged.record) {
        if (it != textures_.end()) destroyTexture(id);
        setTexture(id, std::move(staged.record));
    }
    return size(width, height);
}

namespace {

// float16ToFloat32 (webgpu.js).
double float16ToFloat32(uint16_t h) {
    const int sign = (h >> 15) & 0x1;
    const int exponent = (h >> 10) & 0x1f;
    const int mantissa = h & 0x3ff;
    if (exponent == 0) {
        if (mantissa == 0) return sign ? -0.0 : 0.0;
        const double f = mantissa / 1024.0;
        return (sign ? -1 : 1) * f * js::pow(2, -14);
    } else if (exponent == 31) {
        if (mantissa == 0) return sign ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
        return std::numeric_limits<double>::quiet_NaN();
    }
    const double f = 1 + mantissa / 1024.0;
    return (sign ? -1 : 1) * f * js::pow(2, exponent - 15);
}

// Math.max(0, Math.min(255, Math.round(v * 255))) stored in a Uint8Array.
uint8_t toByte(double v) {
    const double clamped = js::max(0, js::min(255, js::round(v * 255)));
    return std::isnan(clamped) ? 0 : static_cast<uint8_t>(clamped);
}

}  // namespace

Pixels WebGPUBackend::readPixels(const JsString& textureId) {
    const auto it = textures_.find(textureId);
    if (it == textures_.end()) throw JsError(u"Error", u"Texture " + textureId + u" not found");
    const std::shared_ptr<TextureRecord> tex = it->second;
    const Handle handle = tex->handle;
    const Value width = tex->width;
    const Value height = tex->height;
    const bool singleHalf = jsv::strict_equals(tex->gpuFormat, Value(u"r16float"));
    const bool singleFloat = jsv::strict_equals(tex->gpuFormat, Value(u"r32float"));
    double bytesPerPixel = 4;
    if (singleHalf) {
        bytesPerPixel = 2;
    } else if (jsv::strict_equals(tex->gpuFormat, Value(u"rgba16float"))) {
        bytesPerPixel = 8;
    } else if (jsv::strict_equals(tex->gpuFormat, Value(u"rgba32float"))) {
        bytesPerPixel = 16;
    }
    const double w = jsv::to_number(width);
    const double h = jsv::to_number(height);
    const double bytesPerRow = std::ceil(w * bytesPerPixel / 256) * 256;
    const double bufferSize = bytesPerRow * h;
    TempBufferGuard stagingGuard(device_, device_.createBuffer(BufferDescriptor{bufferSize, BufferUsage::CopyDst | BufferUsage::MapRead}));
    HandleGuard encoderGuard(device_, device_.createCommandEncoder());
    device_.copyTextureToBuffer(encoderGuard.handle, TexelCopyTextureInfo{handle}, stagingGuard.handle,
                                TexelCopyBufferLayout{0, bytesPerRow, std::nullopt}, Extent3D{w, h, 1});
    HandleGuard cmdGuard(device_, device_.finish(encoderGuard.handle));
    encoderGuard.disarm();
    device_.submit({cmdGuard.handle});
    cmdGuard.disarm();
    const std::vector<uint8_t> mapped = device_.mapRead(stagingGuard.handle);
    stagingGuard.mapped = true;

    const double length = w * h * 4;
    Pixels out{width, height, std::vector<uint8_t>(length > 0 ? size_t(length) : 0)};
    const auto u16 = [&](double index) -> uint16_t {
        if (!(index >= 0) || (index + 1) * 2 > double(mapped.size() & ~size_t(1))) return 0;
        uint16_t value = 0;
        std::memcpy(&value, mapped.data() + size_t(index) * 2, 2);
        return value;
    };
    const auto f32 = [&](double index) -> double {
        if (!(index >= 0) || (index + 1) * 4 > double(mapped.size() & ~size_t(3))) {
            return std::numeric_limits<double>::quiet_NaN();
        }
        float value = 0;
        std::memcpy(&value, mapped.data() + size_t(index) * 4, 4);
        return double(value);
    };
    const auto outRow = [&](double row) { return tex->topDown ? row : h - 1 - row; };
    if (singleHalf || singleFloat) {
        for (double row = 0; row < h; ++row) {
            for (double col = 0; col < w; ++col) {
                const double srcPixel = row * bytesPerRow / bytesPerPixel + col;
                const uint8_t gray = toByte(singleHalf ? float16ToFloat32(u16(srcPixel)) : f32(srcPixel));
                const auto dstPixel = size_t((outRow(row) * w + col) * 4);
                out.data[dstPixel] = out.data[dstPixel + 1] = out.data[dstPixel + 2] = gray;
                out.data[dstPixel + 3] = 255;
            }
        }
    } else if (bytesPerPixel == 8) {
        for (double row = 0; row < h; row++) {
            const double srcRowOffset = (row * bytesPerRow) / 2;
            for (double col = 0; col < w; col++) {
                const double srcPixel = srcRowOffset + col * 4;
                const size_t dstPixel = size_t((outRow(row) * w + col) * 4);
                for (int c = 0; c < 4; c++) out.data[dstPixel + size_t(c)] = toByte(float16ToFloat32(u16(srcPixel + c)));
            }
        }
    } else if (bytesPerPixel == 16) {
        for (double row = 0; row < h; row++) {
            const double srcRowOffset = (row * bytesPerRow) / 4;
            for (double col = 0; col < w; col++) {
                const double srcPixel = srcRowOffset + col * 4;
                const size_t dstPixel = size_t((outRow(row) * w + col) * 4);
                for (int c = 0; c < 4; c++) out.data[dstPixel + size_t(c)] = toByte(f32(srcPixel + c));
            }
        }
    } else {
        for (double row = 0; row < h; row++) {
            const size_t srcOffset = size_t(row * bytesPerRow);
            const size_t dstOffset = size_t(outRow(row) * w * 4);
            const size_t end = std::min(mapped.size(), srcOffset + size_t(w * 4));
            if (srcOffset < end) std::copy(mapped.begin() + long(srcOffset), mapped.begin() + long(end), out.data.begin() + long(dstOffset));
        }
    }
    device_.unmap(stagingGuard.handle);
    stagingGuard.mapped = false;
    device_.destroyBuffer(stagingGuard.handle);
    stagingGuard.destroyed = true;
    device_.release(stagingGuard.handle);
    stagingGuard.disarm();
    return out;
}

WebGPUBackend::Buffer WebGPUBackend::bufferFor(double size) {
    for (size_t i = 0; i < uniformBufferPool_.size(); ++i) {
        if (uniformBufferPool_[i].size >= size) {
            const Buffer buffer = uniformBufferPool_[i];
            uniformBufferPool_.erase(uniformBufferPool_.begin() + long(i));
            return buffer;
        }
    }
    return Buffer{device_.createBuffer(BufferDescriptor{size, BufferUsage::Uniform | BufferUsage::CopyDst}), size};
}

std::optional<Handle> WebGPUBackend::uniformBuffer(const Value& pass, const FrameState& state, const ProgramUniforms* program) {
    static const ProgramUniforms none;
    const auto write = packer_.createUniformBuffer(jsv::member(pass, u"uniforms"), state.globalUniforms, program ? *program : none);
    if (!write) return std::nullopt;
    const Buffer buffer = bufferFor(write->bufferSize);
    HandleGuard bufferGuard(device_, buffer.handle);
    device_.writeBuffer(buffer.handle, 0, write->bytes);
    activeUniformBuffers_.push_back(buffer);
    bufferGuard.disarm();
    return buffer.handle;
}

std::optional<WebGPUBackend::Buffer> WebGPUBackend::singleUniformBuffer(const Value& value, const JsString& typeDecl) {
    const auto write = packer_.createSingleUniformBuffer(value, typeDecl);
    if (!write) return std::nullopt;
    const Buffer buffer = bufferFor(write->bufferSize);
    HandleGuard bufferGuard(device_, buffer.handle);
    device_.writeBuffer(buffer.handle, 0, write->bytes);
    bufferGuard.disarm();
    return buffer;
}

Handle WebGPUBackend::storageBuffer(const wgsl::Binding& binding, const FrameState& state) {
    const JsString& name = binding.name;
    const double width = jsv::to_number(jsv::truthy(state.screenWidth) ? state.screenWidth : Value(1280.0));
    const double height = jsv::to_number(jsv::truthy(state.screenHeight) ? state.screenHeight : Value(720.0));
    double byteSize = 0;
    if (name == u"output_buffer" || name == u"outputBuffer") {
        byteSize = width * height * 4 * 4;
    } else if (name == u"stats_buffer") {
        const double numWorkgroups = std::ceil(width / 8) * std::ceil(height / 8);
        byteSize = (2 + numWorkgroups * 2) * 4;
    } else if (contains(name, u"downsample")) {
        byteSize = std::ceil(width / 4) * std::ceil(height / 4) * 4 * 4;
    } else {
        byteSize = width * height * 4 * 4;
    }
    byteSize = jsMax(256, byteSize);
    byteSize = std::ceil(byteSize / 256) * 256;
    const auto existing = storageBuffers_.find(name);
    if (existing != storageBuffers_.end() && existing->second.size >= byteSize) return existing->second.handle;
    const Buffer buffer{device_.createBuffer(BufferDescriptor{byteSize, BufferUsage::Storage | BufferUsage::CopySrc | BufferUsage::CopyDst}), byteSize};
    if (existing != storageBuffers_.end()) retiredStorageBuffers_.push_back(existing->second);
    storageBuffers_[name] = buffer;
    return buffer.handle;
}

// state.surfaces?.[name]. getFrameState sets a surface only when its texture
// exists, so a surface naming a missing texture is absent. An Object.prototype
// member (toString, __proto__) is inherited by the surfaces object: present,
// with no view and no size.
const TextureRecord* WebGPUBackend::surfaceTexture(const FrameState& state, const JsString& name) const {
    for (const auto& [surface, id] : state.surfaces) {
        if (surface != name) continue;
        if (const TextureRecord* record = texture(id)) return record;
        break;
    }
    static const TextureRecord inherited;
    if (jsv::has_property(Value(Object{}), name)) return &inherited;
    return nullptr;
}

std::optional<Handle> WebGPUBackend::outputStorageView(const FrameState& state) {
    auto writeView = [&](const Value& writeTex) -> std::optional<Handle> {
        if (!jsv::truthy(writeTex)) return std::nullopt;
        const TextureRecord* record = textureFor(writeTex);
        if (!record) return std::nullopt;
        return record->renderView ? *record->renderView : record->view;
    };
    if (jsv::truthy(state.renderSurface)) {
        const Value* writeTex = lookup(state.writeSurfaces, jsv::to_property_key(state.renderSurface));
        if (writeTex) if (auto view = writeView(*writeTex)) return view;
    }
    const Value width = jsv::truthy(state.screenWidth) ? state.screenWidth : Value(1280.0);
    const Value height = jsv::truthy(state.screenHeight) ? state.screenHeight : Value(720.0);
    const JsString widthText = jsv::to_string(width);
    const JsString heightText = jsv::to_string(height);
    const JsString key = u"outputStorage_" + widthText + u"x" + heightText;
    if (const auto it = fallbackStorageViews_.find(key); it != fallbackStorageViews_.end()) return it->second;
    TextureDescriptor descriptor;
    descriptor.size = extent(width, height);
    descriptor.format = u"rgba16float";
    descriptor.usage = TextureUsage::StorageBinding | TextureUsage::TextureBinding | TextureUsage::CopySrc |
                       TextureUsage::CopyDst | TextureUsage::RenderAttachment;
    const Handle texture = device_.createTexture(descriptor);
    fallbackStorageTextures_.push_back(texture);
    const Handle view = device_.createView(texture, {});
    fallbackStorageViews_[key] = view;
    return view;
}

std::optional<Handle> WebGPUBackend::storageTextureView(const wgsl::Binding& binding, const Value& pass, const FrameState& state) {
    const Value passStorage = jsv::member(pass, u"storageTextures");
    const Value storageTextures = jsv::truthy(passStorage) ? passStorage : Value(Object{});
    const Value textureId = jsv::member(storageTextures, binding.name);
    if (!jsv::truthy(textureId)) {
        if (binding.name == u"output_texture") return outputStorageView(state);
        return std::nullopt;
    }
    if (jsv::strict_equals(textureId, Value(u"outputTex"))) return outputStorageView(state);
    auto viewOf = [](const TextureRecord* record) -> std::optional<Handle> {
        if (!record) return std::nullopt;
        return record->renderView ? *record->renderView : record->view;
    };
    static const jsre::Regex surfacePattern(u"^o[0-7]$");
    const JsString idText = jsv::to_string(textureId);
    if (surfacePattern.test(idText)) {
        if (const Value* writeTex = lookup(state.writeSurfaces, idText); writeTex && jsv::truthy(*writeTex)) {
            if (auto view = viewOf(textureFor(*writeTex))) return view;
        }
    }
    if (const auto surfaceName = parseGlobalName(textureId)) {
        if (const Value* writeTex = lookup(state.writeSurfaces, *surfaceName); writeTex && jsv::truthy(*writeTex)) {
            if (auto view = viewOf(textureFor(*writeTex))) return view;
        }
    }
    if (auto view = viewOf(textureFor(textureId))) return view;
    return std::nullopt;
}

Handle WebGPUBackend::legacyBindGroup(const Value& pass, const ProgramInfo& program, const FrameState& state) {
    if (!program.pipeline) {
        throw JsError(u"Error", u"Program '" + jsv::to_string(jsv::member(pass, u"program"))
                      + u"' has no eager pipeline to take a bind group layout from: "
                        u"its fragment stage declares " + utf8_to_js(std::to_string(program.fragmentOutputCount))
                      + u" @location outputs, so it is MRT-only. The legacy bind group path is for shaders with no "
                        u"@binding declarations at all; declare them so the parsed-binding path builds the group instead.");
    }
    std::vector<BindGroupEntry> entries;
    double binding = 0;
    const Value inputs = jsv::member(pass, u"inputs");
    if (jsv::truthy(inputs)) {
        for (const auto& [samplerName, texId] : jsv::entries(inputs)) {
            Handle view = 0;
            if (jsv::strict_equals(texId, Value(u"none"))) {
                view = dummyTextureView_;
            } else if (const auto surfaceName = parseGlobalName(texId)) {
                if (const TextureRecord* record = surfaceTexture(state, *surfaceName)) view = record->view;
            } else if (const TextureRecord* record = textureFor(texId)) {
                view = record->view;
            }
            if (!view) view = dummyTextureView_;
            entries.push_back(BindGroupEntry{binding++, BindGroupEntry::Kind::TextureView, view});
            const TextureRecord* texRec = textureOrUnscoped(texId);
            const char16_t* legacyDefault = u"nearest";
            if (texRec && texRec->isExternal) legacyDefault = u"default";
            else if (texRec && texRec->is3D) legacyDefault = jsv::strict_equals(texRec->filter, Value(u"linear")) ? u"default" : u"nearest";
            else if (texRec && texRec->mipmaps) legacyDefault = u"mipmap";
            const Value requested = jsv::member(jsv::member(pass, u"samplerTypes"), samplerName);
            entries.push_back(BindGroupEntry{binding++, BindGroupEntry::Kind::Sampler,
                                             sampler(jsv::truthy(requested) ? requested : Value(legacyDefault))});
        }
    }
    if (jsv::truthy(jsv::member(pass, u"uniforms")) || jsv::truthy(state.globalUniforms)) {
        if (const auto buffer = uniformBuffer(pass, state, nullptr)) {
            entries.push_back(BindGroupEntry{binding++, BindGroupEntry::Kind::Buffer, *buffer});
        }
    }
    const Handle layout = device_.getBindGroupLayout(program.pipeline, 0);
    return device_.createBindGroup(layout, entries);
}

Handle WebGPUBackend::createBindGroup(const Value& pass, const ProgramInfo& program, const FrameState& state,
                                      std::optional<Handle> pipeline) {
    std::vector<const wgsl::Binding*> bindings;
    for (const wgsl::Binding& binding : program.bindings) bindings.push_back(&binding);
    const Handle targetPipeline = pipeline && *pipeline ? *pipeline : program.pipeline;
    const Value inputs = jsv::member(pass, u"inputs");

    // A multi-entry-point compute shader binds only what this pass's entry point uses.
    const Value entryPoint = jsv::member(pass, u"entryPoint");
    if (jsv::truthy(entryPoint) && program.isCompute) {
        std::vector<JsString> needed;
        auto add = [&](const JsString& name) { if (std::find(needed.begin(), needed.end(), name) == needed.end()) needed.push_back(name); };
        if (jsv::truthy(inputs)) for (const JsString& key : jsv::keys(inputs)) add(key);
        const Value outputs = jsv::member(pass, u"outputs");
        if (jsv::truthy(outputs)) for (const JsString& key : jsv::keys(outputs)) add(key);
        const std::vector<double>* usedBindings = nullptr;
        if (entryPoint.is_string()) {
            for (const auto& [name, used] : program.entryPointBindings) if (name == entryPoint.as_string()) usedBindings = &used;
        }
        const Value storageTextures = jsv::member(pass, u"storageTextures");
        if (jsv::truthy(storageTextures)) {
            for (const JsString& storageName : jsv::keys(storageTextures)) {
                const wgsl::Binding* binding = nullptr;
                for (const wgsl::Binding* b : bindings) {
                    if (b->name == storageName && b->type == u"storage_texture") { binding = b; break; }
                }
                if (binding && (!usedBindings || std::find(usedBindings->begin(), usedBindings->end(), binding->binding) != usedBindings->end())) {
                    add(storageName);
                }
            }
        }
        add(u"params");
        for (const wgsl::Binding* b : bindings) if (b->type == u"storage") add(b->name);
        std::vector<const wgsl::Binding*> kept;
        for (const wgsl::Binding* b : bindings) {
            if (std::find(needed.begin(), needed.end(), b->name) != needed.end()) kept.push_back(b);
        }
        bindings = std::move(kept);
    }

    // Input names to texture views.
    std::vector<std::pair<JsString, Handle>> textureMap;
    auto mapSet = [&](const JsString& name, Handle view) {
        for (auto& [key, value] : textureMap) if (key == name) { value = view; return; }
        textureMap.emplace_back(name, view);
    };
    auto mapGet = [&](const JsString& name) -> Handle {
        for (const auto& [key, value] : textureMap) if (key == name) return value;
        return 0;
    };
    static const jsre::Regex meshData(u"^global_mesh\\d+_(?:positions|normals|uvs)$");
    if (jsv::truthy(inputs)) {
        for (const auto& [inputName, texId] : jsv::entries(inputs)) {
            Handle view = 0;
            const auto surfaceName = parseGlobalName(texId);
            const bool isMeshData = texId.is_string() && meshData.test(unscoped(texId.as_string()));
            if (isMeshData) {
                const TextureRecord* meshTex = textureFor(texId);
                if (!meshTex) meshTex = texture(unscoped(texId.as_string()));
                view = meshTex ? meshTex->view : 0;
            } else if (surfaceName) {
                const TextureRecord* surface = surfaceTexture(state, *surfaceName);
                if (surface && surface->view) {
                    view = surface->view;
                } else {
                    const TextureRecord* record = textureFor(texId);
                    if (!record) {
                        const JsString un = unscoped(texId.as_string());
                        if (un != texId.as_string()) record = texture(un);
                    }
                    view = record ? record->view : 0;
                }
            } else if (const TextureRecord* record = textureFor(texId)) {
                view = record->view;
            }
            if (view) {
                mapSet(inputName, view);
                if (inputName == u"inputTex") {
                    mapSet(u"tex0", view);
                    mapSet(u"inputColor", view);
                }
            }
        }
    }

    // Surface inputs sample nearest, as WebGL2 does; external media linear;
    // mipmapped textures through the mipmap sampler.
    const char16_t* inputSamplerDefault = u"nearest";
    if (jsv::truthy(inputs)) {
        bool external = false, mipmapped = false;
        for (const Value& texId : jsv::values(inputs)) {
            const TextureRecord* record = textureOrUnscoped(texId);
            if (record && record->isExternal) external = true;
        }
        if (!external) {
            for (const Value& texId : jsv::values(inputs)) {
                const TextureRecord* record = textureOrUnscoped(texId);
                if (record && record->mipmaps) mipmapped = true;
            }
        }
        inputSamplerDefault = external ? u"default" : mipmapped ? u"mipmap" : u"nearest";
    }

    std::vector<BindGroupEntry> entries;
    for (const wgsl::Binding* binding : bindings) {
        if (binding->group != 0) continue;
        if (binding->type == u"texture") {
            Handle view = mapGet(binding->name);
            if (!view && startsWith(binding->name, u"tex")) {
                const double idx = parseLeadingDigits(binding->name.substr(3));
                const std::vector<JsString> inputKeys = jsv::keys(jsv::truthy(inputs) ? inputs : Value(Object{}));
                if (!std::isnan(idx) && idx < double(inputKeys.size())) view = mapGet(inputKeys[size_t(idx)]);
            }
            if (!view) view = dummyTextureView_;
            entries.push_back(BindGroupEntry{binding->binding, BindGroupEntry::Kind::TextureView, view});
        } else if (binding->type == u"sampler") {
            Value samplerType = jsv::member(jsv::member(pass, u"samplerTypes"), binding->name);
            if (!jsv::truthy(samplerType)) {
                Value sampledName;  // Map.get: undefined when absent, null when several textures
                for (const auto& [name, textureName] : program.samplerTextureNames) {
                    if (name == binding->name) sampledName = textureName ? Value(*textureName) : Value::null();
                }
                const Value texId = jsv::member(inputs, jsv::to_property_key(sampledName));
                const TextureRecord* sampled = textureOrUnscoped(texId);
                if (sampled && sampled->is3D) {
                    samplerType = Value(jsv::strict_equals(sampled->filter, Value(u"nearest")) ? u"nearest" : u"default");
                } else {
                    samplerType = Value(inputSamplerDefault);
                }
            }
            entries.push_back(BindGroupEntry{binding->binding, BindGroupEntry::Kind::Sampler, sampler(samplerType)});
        } else if (binding->type == u"uniform") {
            if (isStructUniform(binding->typeDecl)) {
                if (const auto buffer = uniformBuffer(pass, state, &program.uniforms)) {
                    entries.push_back(BindGroupEntry{binding->binding, BindGroupEntry::Kind::Buffer, *buffer});
                }
            } else {
                Value value = uniformValue(pass, state, binding->name);
                if (value.is_undefined() || value.is_null() ||
                    (!value.is_number() && !value.is_bool() && !value.is_array() && !value.is_float32_array())) {
                    value = defaultUniform(binding->typeDecl);
                }
                if (const auto buffer = singleUniformBuffer(value, binding->typeDecl)) {
                    HandleGuard bufferGuard(device_, buffer->handle);
                    activeUniformBuffers_.push_back(*buffer);
                    bufferGuard.disarm();
                    entries.push_back(BindGroupEntry{binding->binding, BindGroupEntry::Kind::Buffer, buffer->handle});
                }
            }
        } else if (binding->type == u"storage") {
            entries.push_back(BindGroupEntry{binding->binding, BindGroupEntry::Kind::Buffer, storageBuffer(*binding, state)});
        } else if (binding->type == u"storage_texture") {
            if (const auto view = storageTextureView(*binding, pass, state)) {
                entries.push_back(BindGroupEntry{binding->binding, BindGroupEntry::Kind::TextureView, *view});
            }
        }
    }

    // Reflection can produce an empty layout. Only a program supplied
    // without reflection metadata needs the legacy entry builder.
    if (bindings.empty() && !program.hasReflectedBindings) {
        return legacyBindGroup(pass, program, state);
    }
    // An automatic layout omits group 0 when the entry point uses no resources.
    // The reference returns null and skips setBindGroup for that pass.
    if (bindings.empty()) return 0;
    if (!targetPipeline) throw JsError(u"TypeError", u"Cannot read properties of null (reading 'getBindGroupLayout')");
    const auto layout = device_.getBindGroupLayout(targetPipeline, 0);
    return createBindGroupFromEntries(layout, entries);
}

namespace {
// parseDiagnosticText's bindingIndex: /binding index (\d+) not present/.
std::optional<double> bindingIndex(const JsError& error) {
    static const jsre::Regex pattern(u"binding index (\\d+) not present");
    const JsString& message = error.message();
    const auto m = pattern.exec(message);
    if (!m) return std::nullopt;
    return jsv::to_number(Value(m->str(message, 1)));
}
}  // namespace

// Retries without each entry the device names as absent from the layout, up
// to ten times, as the reference does for bindings an entry point optimized out.
Handle WebGPUBackend::createBindGroupFromEntries(Handle layout, const std::vector<BindGroupEntry>& entries) {
    try {
        return device_.createBindGroup(layout, entries);
    } catch (const DeviceError& error) {
        std::optional<double> problem = bindingIndex(error);
        if (!problem) throw;
        std::vector<BindGroupEntry> current = entries;
        for (int attempt = 0; attempt < 10; ++attempt) {
            std::vector<BindGroupEntry> kept;
            for (const BindGroupEntry& entry : current) if (entry.binding != *problem) kept.push_back(entry);
            current = std::move(kept);
            try {
                return device_.createBindGroup(layout, current);
            } catch (const DeviceError& retryError) {
                const std::optional<double> next = bindingIndex(retryError);
                if (!next) throw;
                problem = next;
            }
        }
        throw;
    }
}

namespace {
// `throw { code, pass, ... }`: members left undefined are dropped, as JSON drops them.
[[noreturn]] void throwCode(const char16_t* code, std::initializer_list<std::pair<const char16_t*, Value>> members) {
    Object thrown;
    thrown.set(u"code", Value(code));
    for (const auto& [key, value] : members) thrown.set(key, value);
    throw ThrownValue(Value(std::move(thrown)));
}
// `${value || fallback}` in a template literal.
JsString orText(const Value& value, const char16_t* fallback) {
    return jsv::truthy(value) ? jsv::to_string(value) : JsString(fallback);
}
}  // namespace

Handle WebGPUBackend::encoder() const {
    if (!commandEncoder_) throw JsError(u"TypeError", u"Cannot read properties of null (reading 'beginRenderPass')");
    return commandEncoder_;
}

void WebGPUBackend::executePass(const Value& pass, const FrameState& state) {
    const Value programId = jsv::get(pass, u"program");
    const auto it = programId.is_string() ? programs_.find(programId.as_string()) : programs_.end();
    if (it == programs_.end()) {
        throwCode(u"ERR_PROGRAM_NOT_FOUND", {{u"pass", jsv::member(pass, u"id")}, {u"program", programId}});
    }
    if (it->second.isCompute) executeComputePass(pass, it->second, state);
    else executeRenderPass(pass, it->second, state);
}

std::optional<WebGPUBackend::Viewport> WebGPUBackend::resolveViewport(const Value& pass, const TextureRecord* tex) const {
    Value viewport = jsv::member(pass, u"viewportResolved");
    if (!jsv::truthy(viewport)) viewport = jsv::member(pass, u"viewport");
    if (jsv::truthy(viewport)) {
        return Viewport{jsv::member(viewport, u"x"), jsv::member(viewport, u"y"), jsv::member(viewport, u"w"), jsv::member(viewport, u"h")};
    }
    if (tex && jsv::truthy(tex->width) && jsv::truthy(tex->height)) return Viewport{Value(0.0), Value(0.0), tex->width, tex->height};
    return std::nullopt;  // no canvas context
}

Value WebGPUBackend::resolvePointCount(const Value& pass, const FrameState& state, const Value& outputId,
                                       const TextureRecord* outputTex) const {
    Value count = jsv::member(pass, u"count");
    if (!jsv::truthy(count)) count = Value(1000.0);
    const bool input = jsv::strict_equals(count, Value(u"input"));
    if (jsv::strict_equals(count, Value(u"auto")) || jsv::strict_equals(count, Value(u"screen")) || input) {
        const TextureRecord* refTex = nullptr;
        const Value inputs = jsv::member(pass, u"inputs");
        if (input && jsv::truthy(inputs)) {
            Value stateInputId = jsv::member(inputs, u"xyzTex");
            if (!jsv::truthy(stateInputId)) stateInputId = jsv::member(inputs, u"inputTex");
            if (jsv::truthy(stateInputId)) {
                if (const auto surfaceName = parseGlobalName(stateInputId)) refTex = surfaceTexture(state, *surfaceName);
                else refTex = textureFor(stateInputId);
            }
        } else {
            refTex = outputTex ? outputTex : textureFor(outputId);
        }
        if (refTex && jsv::truthy(refTex->width) && jsv::truthy(refTex->height)) {
            count = Value(jsv::to_number(refTex->width) * jsv::to_number(refTex->height));
        }
    }
    return count;
}

Value WebGPUBackend::resolveMeshVertexCount(const Value& pass, const FrameState& state, const TextureRecord*) const {
    Value count = jsv::member(pass, u"count");
    if (!jsv::truthy(count)) count = Value(3.0);
    const Value countUniform = jsv::member(pass, u"countUniform");
    if (jsv::truthy(countUniform)) {
        const JsString name = jsv::to_property_key(countUniform);
        Value uniformValue = jsv::member(jsv::member(pass, u"uniforms"), name);
        if (uniformValue.is_undefined()) uniformValue = jsv::member(state.globalUniforms, name);
        if (uniformValue.is_number() && uniformValue.as_number() > 0) return uniformValue;
    }
    // count === 'auto' || count === 'input' || count <= 0
    const bool lessEqualZero = count.is_string() ? jsv::to_number(count) <= 0 : jsv::to_number(count) <= 0;
    if (jsv::strict_equals(count, Value(u"auto")) || jsv::strict_equals(count, Value(u"input")) || lessEqualZero) {
        const TextureRecord* refTex = nullptr;
        const Value inputs = jsv::member(pass, u"inputs");
        if (jsv::truthy(inputs)) {
            Value meshInputId = jsv::member(inputs, u"meshPositions");
            if (!jsv::truthy(meshInputId)) meshInputId = jsv::member(inputs, u"inputTex");
            if (jsv::truthy(meshInputId)) {
                refTex = textureFor(meshInputId);
                if (!refTex) {
                    if (!meshInputId.is_string()) throw JsError(u"TypeError", u"meshInputId.replace is not a function");
                    const JsString un = unscoped(meshInputId.as_string());
                    if (un != meshInputId.as_string()) refTex = texture(un);
                }
                if (!refTex) {
                    if (const auto surfaceName = parseGlobalName(meshInputId)) refTex = surfaceTexture(state, *surfaceName);
                }
            }
        }
        if (refTex && jsv::truthy(refTex->width) && jsv::truthy(refTex->height)) {
            count = Value(jsv::to_number(refTex->width) * jsv::to_number(refTex->height));
        } else {
            count = Value(3.0);
        }
    }
    return count;
}

Handle WebGPUBackend::renderPipeline(ProgramInfo& program, const JsString& key, RenderPipelineDescriptor descriptor) {
    for (const auto& [cached, pipeline] : program.pipelineCache) if (cached == key) return pipeline;
    const Handle pipeline = device_.createRenderPipeline(descriptor);
    trackProgramHandle(program, pipeline);
    program.pipelineCache.emplace_back(key, pipeline);
    return pipeline;
}

Handle WebGPUBackend::resolveRenderPipeline(ProgramInfo& program, const Value& blend, const JsString& topology, const Value& format) {
    // getPipelineKey({ blend, topology, format })
    const JsString key = topology + u"|" + (jsv::truthy(blend) ? utf8_to_js(json::stringify(blend)) : JsString(u"noblend")) +
                         u"|" + orText(format, u"rgba16float");
    for (const auto& [cached, pipeline] : program.pipelineCache) if (cached == key) return pipeline;
    RenderPipelineDescriptor descriptor;
    descriptor.vertexModule = program.vertexModule ? program.vertexModule : defaultVertexModule();
    descriptor.vertexEntryPoint = program.vertexEntryPoint.empty() ? runtimeShader(u"defaultVertexEntryPoint") : program.vertexEntryPoint;
    descriptor.fragmentModule = program.fragmentModule ? program.fragmentModule : program.module;
    descriptor.fragmentEntryPoint = program.fragmentEntryPoint.empty() ? runtimeShader(u"defaultFragmentEntryPoint") : program.fragmentEntryPoint;
    const Value targetFormat = jsv::truthy(format) ? format : jsv::truthy(program.outputFormat) ? program.outputFormat : Value(u"rgba16float");
    descriptor.targets.push_back(ColorTargetState{jsv::to_string(targetFormat), resolveBlendState(blend)});
    descriptor.topology = topology;
    return renderPipeline(program, key, std::move(descriptor));
}

Handle WebGPUBackend::resolve3DRenderPipeline(ProgramInfo& program, const Value& blend, const Value& format) {
    const JsString key = u"3d|" + orText(format, u"rgba16float") + u"|" +
                         (jsv::truthy(blend) ? utf8_to_js(json::stringify(blend)) : JsString(u"noblend"));
    for (const auto& [cached, pipeline] : program.pipelineCache) if (cached == key) return pipeline;
    RenderPipelineDescriptor descriptor;
    descriptor.vertexModule = program.vertexModule ? program.vertexModule : defaultVertexModule();
    descriptor.vertexEntryPoint = program.vertexEntryPoint.empty() ? runtimeShader(u"defaultVertexEntryPoint") : program.vertexEntryPoint;
    descriptor.fragmentModule = program.fragmentModule ? program.fragmentModule : program.module;
    descriptor.fragmentEntryPoint = program.fragmentEntryPoint.empty() ? runtimeShader(u"defaultFragmentEntryPoint") : program.fragmentEntryPoint;
    const Value targetFormat = jsv::truthy(format) ? format : jsv::truthy(program.outputFormat) ? program.outputFormat : Value(u"rgba16float");
    descriptor.targets.push_back(ColorTargetState{jsv::to_string(targetFormat), resolveBlendState(blend)});
    descriptor.topology = u"triangle-list";
    descriptor.cullMode = u"back";
    descriptor.frontFace = u"cw";  // the WGSL flips Y, which reverses the winding
    descriptor.depthStencil = DepthStencilState{u"depth24plus", true, JsString(u"less")};
    return renderPipeline(program, key, std::move(descriptor));
}

Handle WebGPUBackend::resolveMRTRenderPipeline(ProgramInfo& program, const Value& blend, const JsString& topology,
                                               const std::vector<Value>& formats) {
    JsString joined;
    for (size_t i = 0; i < formats.size(); ++i) {
        if (i) joined += u"_";
        if (!formats[i].is_null() && !formats[i].is_undefined()) joined += jsv::to_string(formats[i]);
    }
    const JsString key = u"mrt_" + topology + u"_" + joined + u"_" +
                         (jsv::truthy(blend) ? utf8_to_js(json::stringify(blend)) : JsString(u"noblend"));
    for (const auto& [cached, pipeline] : program.pipelineCache) if (cached == key) return pipeline;
    RenderPipelineDescriptor descriptor;
    for (const Value& format : formats) descriptor.targets.push_back(ColorTargetState{jsv::to_string(format), resolveBlendState(blend)});
    descriptor.vertexModule = program.vertexModule ? program.vertexModule : defaultVertexModule();
    descriptor.vertexEntryPoint = program.vertexEntryPoint.empty() ? runtimeShader(u"defaultVertexEntryPoint") : program.vertexEntryPoint;
    descriptor.fragmentModule = program.fragmentModule ? program.fragmentModule : program.module;
    descriptor.fragmentEntryPoint = program.fragmentEntryPoint.empty() ? runtimeShader(u"defaultFragmentEntryPoint") : program.fragmentEntryPoint;
    descriptor.topology = topology;
    return renderPipeline(program, key, std::move(descriptor));
}

Handle WebGPUBackend::getDepthTexture(const Value& width, const Value& height) {
    constexpr size_t cacheLimit = 4;
    const auto cached = std::find_if(depthTextures_.begin(), depthTextures_.end(), [&](const auto& texture) {
        return jsv::strict_equals(texture->width, width) && jsv::strict_equals(texture->height, height);
    });
    if (cached != depthTextures_.end()) {
        const Handle handle = (*cached)->handle;
        std::rotate(cached, cached + 1, depthTextures_.end());
        return handle;
    }
    TextureDescriptor descriptor;
    descriptor.size = extent(width, height);
    descriptor.format = u"depth24plus";
    descriptor.usage = TextureUsage::RenderAttachment;
    TextureRecord depth;
    depth.handle = device_.createTexture(descriptor);
    depth.width = width;
    depth.height = height;
    const Handle handle = depth.handle;
    depthTextures_.push_back(ownRecord(std::move(depth)));
    if (depthTextures_.size() > cacheLimit) {
        retiredDepthTextures_.push_back(std::move(depthTextures_.front()));
        depthTextures_.erase(depthTextures_.begin());
    }
    return handle;
}

void WebGPUBackend::drawPass(Handle passEncoder, const Value& pass, const FrameState& state, const Value& outputId,
                             const TextureRecord* tex) {
    const Value drawMode = jsv::member(pass, u"drawMode");
    double vertexCount = 3;
    if (jsv::strict_equals(drawMode, Value(u"points"))) {
        vertexCount = jsv::to_number(resolvePointCount(pass, state, outputId, tex));
    } else if (jsv::strict_equals(drawMode, Value(u"billboards"))) {
        vertexCount = jsv::to_number(resolvePointCount(pass, state, outputId, tex)) * 6;
    } else if (jsv::strict_equals(drawMode, Value(u"triangles"))) {
        vertexCount = jsv::to_number(resolveMeshVertexCount(pass, state, tex));
    }
    device_.draw(passEncoder, vertexCount, 1, 0, 0);
    device_.end(passEncoder);
}

void WebGPUBackend::executeRenderPass(const Value& pass, ProgramInfo& program, const FrameState& state) {
    const Value outputs = jsv::member(pass, u"outputs");
    const std::vector<JsString> outputKeys = jsv::keys(jsv::truthy(outputs) ? outputs : Value(Object{}));
    if (jsv::to_number(jsv::member(pass, u"drawBuffers")) > 1 || outputKeys.size() > 1) {
        executeMRTRenderPass(pass, program, state, outputKeys);
        return;
    }
    Value outputId = jsv::get(outputs, u"color");
    if (!jsv::truthy(outputId)) {
        const Array values = jsv::values(outputs);
        outputId = values.empty() ? Value() : values[0];
    }
    if (const auto surfaceName = parseGlobalName(outputId)) {
        if (const Value* writeTex = lookup(state.writeSurfaces, *surfaceName); writeTex && jsv::truthy(*writeTex)) outputId = *writeTex;
    }
    const TextureRecord* outputTex = textureFor(outputId);
    if (!outputTex) outputTex = surfaceTexture(state, jsv::to_property_key(outputId));
    if (!outputTex) {
        throwCode(u"ERR_TEXTURE_NOT_FOUND", {{u"pass", jsv::member(pass, u"id")}, {u"texture", outputId}});
    }
    const Handle targetView = outputTex->renderView ? *outputTex->renderView : outputTex->view;
    const std::optional<Viewport> viewport = resolveViewport(pass, outputTex);
    RenderPassColorAttachment color;
    color.view = targetView;
    color.loadOp = jsv::truthy(jsv::member(pass, u"clear")) ? u"clear" : u"load";
    color.storeOp = u"store";
    const Value resolvedFormat = jsv::truthy(outputTex->gpuFormat) ? outputTex->gpuFormat
        : jsv::truthy(outputTex->format) ? outputTex->format : program.outputFormat;
    const Value drawMode = jsv::member(pass, u"drawMode");
    RenderPassDescriptor descriptor;
    descriptor.colorAttachments.push_back(color);
    Handle pipeline = 0;
    HandleGuard depthViewGuard(device_, 0);
    if (jsv::strict_equals(drawMode, Value(u"triangles"))) {
        const Handle depthTex = getDepthTexture(outputTex->width, outputTex->height);
        RenderPassDepthStencilAttachment depth;
        depth.view = device_.createView(depthTex, {});
        depthViewGuard.handle = depth.view;
        depth.depthClearValue = 1.0;
        depth.depthLoadOp = u"clear";
        depth.depthStoreOp = u"store";
        descriptor.depthStencilAttachment = depth;
        pipeline = resolve3DRenderPipeline(program, jsv::member(pass, u"blend"), resolvedFormat);
    } else {
        const JsString topology = jsv::strict_equals(drawMode, Value(u"points")) ? u"point-list" : u"triangle-list";
        pipeline = resolveRenderPipeline(program, jsv::member(pass, u"blend"), topology, resolvedFormat);
    }
    HandleGuard passGuard(device_, device_.beginRenderPass(encoder(), descriptor));
    // The reference's depth view and bind group are locals of this pass.
    if (depthViewGuard.handle) {
        device_.release(depthViewGuard.handle);
        depthViewGuard.disarm();
    }
    HandleGuard bindGroupGuard(device_, createBindGroup(pass, program, state, pipeline));
    device_.setPipeline(passGuard.handle, pipeline);
    if (bindGroupGuard.handle) {
        device_.setBindGroup(passGuard.handle, 0, bindGroupGuard.handle);
        device_.release(bindGroupGuard.handle);
        bindGroupGuard.disarm();
    }
    if (viewport) {
        const double x = jsv::to_number(viewport->x);
        const double y = jsv::to_number(viewport->y);
        const double w = jsv::to_number(viewport->w);
        const double h = jsv::to_number(viewport->h);
        device_.setViewport(passGuard.handle, x, y, w, h, 0, 1);
    }
    drawPass(passGuard.handle, pass, state, outputId, outputTex);
    passGuard.disarm();
}

void WebGPUBackend::executeMRTRenderPass(const Value& pass, ProgramInfo& program, const FrameState& state,
                                         const std::vector<JsString>& outputKeys) {
    RenderPassDescriptor descriptor;
    std::vector<Value> formats;
    const TextureRecord* viewportTex = nullptr;
    const Value outputs = jsv::get(pass, u"outputs");
    const JsString loadOp = jsv::truthy(jsv::member(pass, u"clear")) ? u"clear" : u"load";
    for (const JsString& outputKey : outputKeys) {
        Value outputId = jsv::get(outputs, outputKey);
        if (const auto surfaceName = parseGlobalName(outputId)) {
            if (const Value* writeTex = lookup(state.writeSurfaces, *surfaceName); writeTex && jsv::truthy(*writeTex)) outputId = *writeTex;
        }
        const TextureRecord* tex = textureFor(outputId);
        if (!tex) tex = surfaceTexture(state, jsv::to_property_key(outputId));
        if (!tex) continue;  // the reference warns and records a missing render target
        if (tex->cube) {
            throw JsError(u"Error", u"Pass '" + jsv::to_string(jsv::member(pass, u"id")) + u"' targets cube texture '"
                          + jsv::to_string(outputId) + u"' from a multiple-render-target pass. "
                          u"Cube render targets are supported only on single-output passes, which select a face via cubeFace.");
        }
        if (!viewportTex) viewportTex = tex;
        formats.push_back(jsv::truthy(tex->gpuFormat) ? tex->gpuFormat
                          : resolveFormat(jsv::truthy(tex->format) ? tex->format : Value(u"rgba16float")));
        RenderPassColorAttachment color;
        color.view = tex->renderView ? *tex->renderView : tex->view;
        color.loadOp = loadOp;
        color.storeOp = u"store";
        descriptor.colorAttachments.push_back(color);
    }
    if (descriptor.colorAttachments.empty()) throwCode(u"ERR_NO_MRT_OUTPUTS", {{u"pass", jsv::member(pass, u"id")}});
    const Value drawMode = jsv::member(pass, u"drawMode");
    const JsString topology = jsv::strict_equals(drawMode, Value(u"points")) ? u"point-list" : u"triangle-list";
    const Handle pipeline = resolveMRTRenderPipeline(program, jsv::member(pass, u"blend"), topology, formats);
    HandleGuard passGuard(device_, device_.beginRenderPass(encoder(), descriptor));
    if (const auto viewport = resolveViewport(pass, viewportTex)) {
        device_.setViewport(passGuard.handle, jsv::to_number(viewport->x), jsv::to_number(viewport->y),
                            jsv::to_number(viewport->w), jsv::to_number(viewport->h), 0, 1);
    }
    HandleGuard bindGroupGuard(device_, createBindGroup(pass, program, state, pipeline));
    device_.setPipeline(passGuard.handle, pipeline);
    if (bindGroupGuard.handle) {
        device_.setBindGroup(passGuard.handle, 0, bindGroupGuard.handle);
        device_.release(bindGroupGuard.handle);
        bindGroupGuard.disarm();
    }
    drawPass(passGuard.handle, pass, state, Value::null(), viewportTex);
    passGuard.disarm();
}

Handle WebGPUBackend::getComputePipeline(ProgramInfo& program, const Value& entryPoint) {
    const JsString target = jsv::truthy(entryPoint) ? jsv::to_string(entryPoint)
        : !program.entryPoint.empty() ? program.entryPoint : JsString(u"main");
    for (const auto& [name, pipeline] : program.pipelines) if (name == target) return pipeline;
    const Handle pipeline = device_.createComputePipeline(ComputePipelineDescriptor{program.module, target});
    trackProgramHandle(program, pipeline);
    program.pipelines.emplace_back(target, pipeline);
    return pipeline;
}

std::vector<Value> WebGPUBackend::resolveWorkgroups(const Value& pass, const FrameState& state) const {
    const Value workgroups = jsv::member(pass, u"workgroups");
    if (jsv::truthy(workgroups)) {
        return {jsv::get_v(workgroups, Value(0.0)), jsv::get_v(workgroups, Value(1.0)), jsv::get_v(workgroups, Value(2.0))};
    }
    const Value size = jsv::member(pass, u"size");
    if (jsv::truthy(size)) {
        // const { x = size.width, y = size.height, z = size.depth || 1 } = size
        Value x = jsv::get(size, u"x");
        if (x.is_undefined()) x = jsv::get(size, u"width");
        Value y = jsv::get(size, u"y");
        if (y.is_undefined()) y = jsv::get(size, u"height");
        Value z = jsv::get(size, u"z");
        if (z.is_undefined()) {
            z = jsv::get(size, u"depth");
            if (!jsv::truthy(z)) z = Value(1.0);
        }
        if (jsv::truthy(x) && jsv::truthy(y)) return {x, y, z};
    }
    const TextureRecord* output = nullptr;
    auto consider = [&](const Value& id) {
        if (output || !jsv::truthy(id)) return;
        const auto fromWrite = [&](const JsString& name) -> const TextureRecord* {
            const Value* target = lookup(state.writeSurfaces, name);
            return target && jsv::truthy(*target) ? textureFor(*target) : nullptr;
        };
        if (jsv::strict_equals(id, Value(u"outputTex")) && jsv::truthy(state.renderSurface))
            output = fromWrite(jsv::to_property_key(state.renderSurface));
        if (!output) output = fromWrite(jsv::to_property_key(id));
        if (!output) {
            if (const auto name = parseGlobalName(id); name && !name->empty()) output = fromWrite(*name);
        }
        if (!output) output = textureFor(id);
    };
    const Value outputs = jsv::member(pass, u"outputs");
    if (jsv::truthy(outputs)) {
        consider(jsv::member(outputs, u"color"));
        for (const auto& id : jsv::values(outputs)) consider(id);
    }
    const Value storage = jsv::member(pass, u"storageTextures");
    if (jsv::truthy(storage)) {
        for (const auto& id : jsv::values(storage)) consider(id);
    }
    if (output && jsv::truthy(output->width) && jsv::truthy(output->height)) {
        return {Value(std::ceil(jsv::to_number(output->width) / 8)), Value(std::ceil(jsv::to_number(output->height) / 8)),
                jsv::truthy(output->depth) ? output->depth : Value(1.0)};
    }
    if (jsv::truthy(state.screenWidth) && jsv::truthy(state.screenHeight)) {
        return {Value(std::ceil(jsv::to_number(state.screenWidth) / 8)), Value(std::ceil(jsv::to_number(state.screenHeight) / 8)), Value(1.0)};
    }
    throwCode(u"ERR_COMPUTE_DISPATCH_UNRESOLVED", {{u"pass", jsv::member(pass, u"id")},
                                                   {u"detail", Value(u"Compute dispatch dimensions could not be inferred")}});
}

void WebGPUBackend::executeComputePass(const Value& pass, ProgramInfo& program, const FrameState& state) {
    const Handle pipeline = getComputePipeline(program, jsv::member(pass, u"entryPoint"));
    HandleGuard bindGroupGuard(device_, createBindGroup(pass, program, state, pipeline));
    const std::vector<Value> workgroups = resolveWorkgroups(pass, state);
    if (!commandEncoder_) throw JsError(u"TypeError", u"Cannot read properties of null (reading 'beginComputePass')");
    HandleGuard passGuard(device_, device_.beginComputePass(commandEncoder_));
    device_.setPipeline(passGuard.handle, pipeline);
    if (bindGroupGuard.handle) {
        device_.setBindGroup(passGuard.handle, 0, bindGroupGuard.handle);
        device_.release(bindGroupGuard.handle);
        bindGroupGuard.disarm();
    }
    // dispatchWorkgroups(x, y = 1, z = 1)
    auto dimension = [](const Value& v) { return v.is_undefined() ? 1.0 : jsv::to_number(v); };
    const double x = jsv::to_number(workgroups[0]);
    const double y = dimension(workgroups[1]);
    const double z = dimension(workgroups[2]);
    device_.dispatchWorkgroups(passGuard.handle, x, y, z);
    device_.end(passGuard.handle);
    passGuard.disarm();

    const wgsl::Binding* outputBuffer = nullptr;
    for (const wgsl::Binding& binding : program.bindings) {
        if ((binding.name == u"output_buffer" || binding.name == u"outputBuffer") && binding.type == u"storage") {
            outputBuffer = &binding;
            break;
        }
    }
    const Value outputs = jsv::member(pass, u"outputs");
    if (outputBuffer && jsv::truthy(outputs)) {
        Value outputId = jsv::member(outputs, u"color");
        if (!jsv::truthy(outputId)) outputId = jsv::member(outputs, u"fragColor");
        if (!jsv::truthy(outputId)) {
            const Array values = jsv::values(outputs);
            outputId = values.empty() ? Value() : values[0];
        }
        if (jsv::truthy(outputId)) copyBufferToTexture(state, outputId, outputBuffer->name);
    }
}

Handle WebGPUBackend::getBufferToTextureRenderPipeline(const Value& format) {
    const JsString key = u"bufferToTexture_" + jsv::to_string(format);
    for (const auto& [cached, pipeline] : bufferToTexturePipelines_) if (cached == key) return pipeline;
    const Handle module = device_.createShaderModule(runtimeShader(u"bufferToTexture"));
    bufferToTextureModules_.push_back(module);
    RenderPipelineDescriptor descriptor;
    descriptor.vertexModule = module;
    descriptor.vertexEntryPoint = u"vs_main";
    descriptor.fragmentModule = module;
    descriptor.fragmentEntryPoint = u"fs_main";
    descriptor.targets.push_back(ColorTargetState{jsv::to_string(format), std::nullopt});
    const Handle pipeline = device_.createRenderPipeline(descriptor);
    bufferToTexturePipelines_.emplace_back(key, pipeline);
    return pipeline;
}

void WebGPUBackend::copyBufferToTexture(const FrameState& state, const Value& outputId, const JsString& bufferName) {
    const auto storage = storageBuffers_.find(bufferName);
    if (storage == storageBuffers_.end()) return;  // the reference warns
    const TextureRecord* outputTex = nullptr;
    if (const auto surfaceName = parseGlobalName(outputId)) {
        if (const Value* writeTex = lookup(state.writeSurfaces, *surfaceName); writeTex && jsv::truthy(*writeTex)) outputTex = textureFor(*writeTex);
    }
    if (!outputTex && jsv::strict_equals(outputId, Value(u"outputTex")) && jsv::truthy(state.renderSurface)) {
        if (const Value* writeTex = lookup(state.writeSurfaces, jsv::to_property_key(state.renderSurface)); writeTex && jsv::truthy(*writeTex)) {
            outputTex = textureFor(*writeTex);
        }
    }
    if (!outputTex) outputTex = textureFor(outputId);
    if (!outputTex) return;  // the reference warns and records a missing render target

    const Value width = jsv::truthy(state.screenWidth) ? state.screenWidth : outputTex->width;
    const Value height = jsv::truthy(state.screenHeight) ? state.screenHeight : outputTex->height;
    // new Uint32Array([width, height, 0, 0])
    auto uint32 = [](const Value& v) {
        const double n = jsv::to_number(v);
        if (!std::isfinite(n)) return uint32_t(0);
        double m = std::fmod(std::trunc(n), 4294967296.0);
        if (m < 0) m += 4294967296.0;
        return uint32_t(m);
    };
    std::vector<uint8_t> params(16, 0);
    const uint32_t w = uint32(width);
    const uint32_t h = uint32(height);
    for (int i = 0; i < 4; ++i) {
        params[i] = uint8_t(w >> (8 * i));
        params[4 + i] = uint8_t(h >> (8 * i));
    }
    HandleGuard paramsGuard(device_, device_.createBuffer(BufferDescriptor{16, BufferUsage::Uniform | BufferUsage::CopyDst}));
    device_.writeBuffer(paramsGuard.handle, 0, params);
    const Handle pipeline = getBufferToTextureRenderPipeline(jsv::truthy(outputTex->gpuFormat) ? outputTex->gpuFormat : Value(u"rgba8unorm"));
    const Handle layout = device_.getBindGroupLayout(pipeline, 0);
    HandleGuard bindGroupGuard(device_, device_.createBindGroup(layout, {BindGroupEntry{0, BindGroupEntry::Kind::Buffer, storage->second.handle},
                                                                         BindGroupEntry{1, BindGroupEntry::Kind::Buffer, paramsGuard.handle}}));
    RenderPassDescriptor descriptor;
    RenderPassColorAttachment color;
    color.view = outputTex->renderView ? *outputTex->renderView : outputTex->view;
    color.loadOp = u"clear";
    color.storeOp = u"store";
    color.clearValue = Color{0, 0, 0, 1};
    descriptor.colorAttachments.push_back(color);
    HandleGuard passGuard(device_, device_.beginRenderPass(encoder(), descriptor));
    device_.setPipeline(passGuard.handle, pipeline);
    if (bindGroupGuard.handle) {
        device_.setBindGroup(passGuard.handle, 0, bindGroupGuard.handle);
        device_.release(bindGroupGuard.handle);
        bindGroupGuard.disarm();
    }
    device_.draw(passGuard.handle, 3, 1, 0, 0);
    device_.end(passGuard.handle);
    passGuard.disarm();
    activeUniformBuffers_.push_back(Buffer{paramsGuard.handle, 16});
    paramsGuard.disarm();
}

namespace {
// mipLevelSize(dim, level): max(1, floor(dim / 2^level)).
double mipLevelSize(const Value& dim, double level) {
    const double size = std::floor(jsv::to_number(dim) / std::pow(2.0, level));
    return std::isnan(size) ? std::nan("") : std::max(1.0, size);
}
std::vector<uint8_t> floatBytes(const std::vector<float>& values) {
    std::vector<uint8_t> bytes(values.size() * 4);
    if (!values.empty()) std::memcpy(bytes.data(), values.data(), bytes.size());
    return bytes;
}
}  // namespace

void WebGPUBackend::uploadCubeFace(const JsString& id, const Value& face, const Value& width, const Value& height,
                                   const std::vector<uint8_t>& data) {
    const TextureRecord* tex = texture(id);
    if (!tex) throw JsError(u"TypeError", u"Cannot read properties of undefined (reading 'handle')");
    const double w = jsv::to_number(width);
    const double h = jsv::to_number(height);
    const double unalignedBytesPerRow = w * 4;
    const double bytesPerRow = std::ceil(unalignedBytesPerRow / 256) * 256;
    std::vector<uint8_t> upload = data;
    if (bytesPerRow != unalignedBytesPerRow) {
        upload.assign(size_t(bytesPerRow * h), 0);
        const size_t src = size_t(unalignedBytesPerRow);
        for (size_t y = 0; y < size_t(h); ++y) {
            for (size_t x = 0; x < src && y * src + x < data.size(); ++x) upload[y * size_t(bytesPerRow) + x] = data[y * src + x];
        }
    }
    TexelCopyTextureInfo destination{tex->handle};
    destination.origin = {0, 0, jsv::to_number(face)};
    TexelCopyBufferLayout layout;
    layout.bytesPerRow = bytesPerRow;
    layout.rowsPerImage = h;
    device_.writeTexture(destination, upload, layout, Extent3D{w, h, 1});
}

// Rows padded to 256 bytes, as uploadDataTexture and uploadMeshData write them.
void WebGPUBackend::writeTextureRows(Handle textureHandle, const std::vector<float>& data, const Value& width,
                                     const Value& height, double bytesPerPixel) {
    const double w = jsv::to_number(width);
    const double h = jsv::to_number(height);
    const double unalignedBytesPerRow = w * bytesPerPixel;
    const double bytesPerRow = std::ceil(unalignedBytesPerRow / 256) * 256;
    std::vector<float> upload = data;
    if (bytesPerRow != unalignedBytesPerRow) {
        const size_t srcRowFloats = size_t(w * 4);
        const size_t dstRowFloats = size_t(bytesPerRow / 4);
        upload.assign(dstRowFloats * size_t(h), 0.0f);
        for (size_t y = 0; y < size_t(h); ++y) {
            for (size_t x = 0; x < srcRowFloats && y * srcRowFloats + x < data.size(); ++x) {
                upload[y * dstRowFloats + x] = data[y * srcRowFloats + x];
            }
        }
    }
    TexelCopyBufferLayout layout;
    layout.bytesPerRow = bytesPerRow;
    layout.rowsPerImage = h;
    device_.writeTexture(TexelCopyTextureInfo{textureHandle}, floatBytes(upload), layout, extent(width, height));
}

Value WebGPUBackend::uploadMeshData(const JsString& meshId, const std::vector<float>& positions,
                                    const std::vector<float>& normals, const std::vector<float>& uvs,
                                    const Value& width, const Value& height, const Value& vertexCount) {
    PendingTexture pos(device_), norm(device_), uv(device_);
    struct Plane {
        JsString id;
        const std::vector<float>& data;
        PendingTexture& staged;
        std::shared_ptr<TextureRecord> current;
    };
    const auto prefix = u"global_" + meshId;
    Plane planes[] = {{prefix + u"_positions", positions, pos, {}},
                      {prefix + u"_normals", normals, norm, {}},
                      {prefix + u"_uvs", uvs, uv, {}}};
    for (auto& plane : planes) {
        plane.current = textureRecord(plane.id);
        if (plane.current && jsv::strict_equals(plane.current->width, width) &&
            jsv::strict_equals(plane.current->height, height)) continue;
        TextureDescriptor descriptor;
        descriptor.size = extent(width, height);
        descriptor.format = u"rgba32float";
        descriptor.usage = TextureUsage::TextureBinding | TextureUsage::CopyDst | TextureUsage::RenderAttachment |
                           TextureUsage::StorageBinding;
        auto& record = plane.staged.record;
        record = ownRecord(TextureRecord{});
        record->handle = device_.createTexture(descriptor);
        record->view = device_.createView(record->handle, {});
        record->width = width;
        record->height = height;
        record->format = Value(u"rgba32f");
        record->gpuFormat = Value(u"rgba32float");
        record->usage = descriptor.usage;
        writeTextureRows(record->handle, plane.data, width, height, 16);
    }
    for (const auto& plane : planes) {
        if (!plane.staged.record) writeTextureRows(plane.current->handle, plane.data, width, height, 16);
    }
    for (auto& plane : planes) {
        if (!plane.staged.record) continue;
        if (plane.current) device_.destroyTexture(plane.current->handle);
        setTexture(plane.id, std::move(plane.staged.record));
    }
    Object result;
    result.set(u"success", Value(true));
    result.set(u"vertexCount", vertexCount);
    return Value(std::move(result));
}

void WebGPUBackend::copyTexture(const JsString& srcId, const JsString& dstId) {
    const TextureRecord* srcTex = texture(srcId);
    const TextureRecord* dstTex = texture(dstId);
    if (!srcTex || !dstTex) return;  // the reference warns
    const auto format = [&](const TextureRecord& tex) {
        return jsv::truthy(tex.gpuFormat) ? tex.gpuFormat
            : resolveFormat(jsv::truthy(tex.format) ? tex.format : Value(u"rgba16float"));
    };
    const bool compatible = jsv::strict_equals(srcTex->width, dstTex->width) &&
        jsv::strict_equals(srcTex->height, dstTex->height) && jsv::strict_equals(format(*srcTex), format(*dstTex)) &&
        (!srcTex->usage || (srcTex->usage & TextureUsage::CopySrc)) &&
        (!dstTex->usage || (dstTex->usage & TextureUsage::CopyDst));
    if (srcTex->is3D || dstTex->is3D) {
        if (!srcTex->is3D || !dstTex->is3D || !compatible || !jsv::strict_equals(srcTex->depth, dstTex->depth)) return;
    } else if (!compatible || srcTex->mipLevels > 1 || dstTex->mipLevels > 1) {
        copyTextureScaled(srcId, dstId);
        return;
    }
    HandleGuard encoderGuard(device_, device_.createCommandEncoder());
    device_.copyTextureToTexture(encoderGuard.handle, TexelCopyTextureInfo{srcTex->handle}, TexelCopyTextureInfo{dstTex->handle},
                                 extent(srcTex->width, srcTex->height, srcTex->is3D ? srcTex->depth : Value(1)));
    HandleGuard cmdGuard(device_, device_.finish(encoderGuard.handle));
    encoderGuard.disarm();
    device_.submit({cmdGuard.handle});
    cmdGuard.disarm();
}

Handle WebGPUBackend::getResamplePipeline(const Value& gpuFormat, const JsString& entryPoint) {
    const JsString key = jsv::to_string(gpuFormat) + u"|" + entryPoint;
    for (const auto& [cached, pipeline] : resamplePipelines_) if (cached == key) return pipeline;
    if (!resampleModule_) resampleModule_ = device_.createShaderModule(runtimeShader(u"resample"));
    RenderPipelineDescriptor descriptor;
    descriptor.vertexModule = resampleModule_;
    descriptor.vertexEntryPoint = u"vs";
    descriptor.fragmentModule = resampleModule_;
    descriptor.fragmentEntryPoint = entryPoint;
    descriptor.targets.push_back(ColorTargetState{jsv::to_string(gpuFormat), std::nullopt});
    const Handle pipeline = device_.createRenderPipeline(descriptor);
    resamplePipelines_.emplace_back(key, pipeline);
    return pipeline;
}

void WebGPUBackend::copyTextureScaled(const JsString& srcId, const JsString& dstId) {
    const TextureRecord* srcTex = texture(srcId);
    const TextureRecord* dstTex = texture(dstId);
    if (!srcTex || !dstTex || dstTex->is3D) return;  // the reference warns
    const Handle srcView = srcTex->renderView ? *srcTex->renderView : srcTex->view;
    const Value dstFormat = jsv::truthy(dstTex->gpuFormat) ? dstTex->gpuFormat
        : resolveFormat(jsv::truthy(dstTex->format) ? dstTex->format : Value(u"rgba16float"));
    const Handle pipeline = getResamplePipeline(dstFormat, u"fsScale");
    TempBufferGuard dimsGuard(device_, device_.createBuffer(BufferDescriptor{16, BufferUsage::Uniform | BufferUsage::CopyDst}));
    // new Float32Array([srcWidth, srcHeight, dstWidth, dstHeight])
    std::vector<uint8_t> dims;
    for (const Value* v : {&srcTex->width, &srcTex->height, &dstTex->width, &dstTex->height}) {
        const float f = static_cast<float>(jsv::to_number(*v));
        uint32_t bits = 0;
        std::memcpy(&bits, &f, 4);
        if (std::isnan(f)) bits = 0x7FC00000u;
        for (int i = 0; i < 4; ++i) dims.push_back(uint8_t(bits >> (8 * i)));
    }
    device_.writeBuffer(dimsGuard.handle, 0, dims);
    HandleGuard encoderGuard(device_, device_.createCommandEncoder());
    RenderPassDescriptor descriptor;
    RenderPassColorAttachment color;
    color.view = dstTex->renderView ? *dstTex->renderView : dstTex->view;
    color.loadOp = u"clear";
    color.storeOp = u"store";
    descriptor.colorAttachments.push_back(color);
    HandleGuard passGuard(device_, device_.beginRenderPass(encoderGuard.handle, descriptor));
    device_.setPipeline(passGuard.handle, pipeline);
    const Handle layout = device_.getBindGroupLayout(pipeline, 0);
    HandleGuard bindGroupGuard(device_, device_.createBindGroup(layout, {BindGroupEntry{0, BindGroupEntry::Kind::TextureView, srcView},
                                                                         BindGroupEntry{1, BindGroupEntry::Kind::Buffer, dimsGuard.handle}}));
    if (bindGroupGuard.handle) {
        device_.setBindGroup(passGuard.handle, 0, bindGroupGuard.handle);
        device_.release(bindGroupGuard.handle);
        bindGroupGuard.disarm();
    }
    device_.draw(passGuard.handle, 3, 1, 0, 0);
    device_.end(passGuard.handle);
    passGuard.disarm();
    HandleGuard cmdGuard(device_, device_.finish(encoderGuard.handle));
    encoderGuard.disarm();
    device_.submit({cmdGuard.handle});
    cmdGuard.disarm();
    device_.destroyBuffer(dimsGuard.handle);
    dimsGuard.destroyed = true;
    device_.release(dimsGuard.handle);
    dimsGuard.disarm();
}

void WebGPUBackend::generateMipmaps(const std::vector<JsString>& ids) {
    for (const JsString& id : ids) {
        const auto it = textures_.find(id);
        if (it == textures_.end()) continue;
        TextureRecord& tex = *it->second;
        if (!tex.mipmaps || tex.is3D || tex.mipViews.empty()) continue;
        const Value dstFormat = jsv::truthy(tex.gpuFormat) ? tex.gpuFormat
            : resolveFormat(jsv::truthy(tex.format) ? tex.format : Value(u"rgba16float"));
        const Handle pipeline = getResamplePipeline(dstFormat, u"fsMip");
        for (double level = 1; level < tex.mipLevels; ++level) {
            const size_t l = size_t(level);
            if (tex.mipBindGroups.empty()) tex.mipBindGroups.assign(size_t(tex.mipLevels), 0);
            Handle bindGroup = tex.mipBindGroups[l];
            if (!bindGroup) {
                const Handle layout = device_.getBindGroupLayout(pipeline, 0);
                bindGroup = device_.createBindGroup(layout, {BindGroupEntry{0, BindGroupEntry::Kind::TextureView, tex.mipViews[l - 1]}});
                tex.mipBindGroups[l] = bindGroup;
            }
            HandleGuard encoderGuard(device_, device_.createCommandEncoder());
            RenderPassDescriptor descriptor;
            RenderPassColorAttachment color;
            color.view = tex.mipViews[l];
            color.loadOp = u"clear";
            color.storeOp = u"store";
            descriptor.colorAttachments.push_back(color);
            HandleGuard passGuard(device_, device_.beginRenderPass(encoderGuard.handle, descriptor));
            device_.setPipeline(passGuard.handle, pipeline);
            const double w = mipLevelSize(tex.width, level);
            const double h = mipLevelSize(tex.height, level);
            device_.setViewport(passGuard.handle, 0, 0, w, h, 0, 1);
            device_.setBindGroup(passGuard.handle, 0, bindGroup);
            device_.draw(passGuard.handle, 3, 1, 0, 0);
            device_.end(passGuard.handle);
            passGuard.disarm();
            HandleGuard cmdGuard(device_, device_.finish(encoderGuard.handle));
            encoderGuard.disarm();
            device_.submit({cmdGuard.handle});
            cmdGuard.disarm();
        }
    }
}

void WebGPUBackend::clearTexture(const JsString& id) {
    const TextureRecord* tex = texture(id);
    if (!tex) return;
    HandleGuard encoderGuard(device_, device_.createCommandEncoder());
    RenderPassDescriptor descriptor;
    RenderPassColorAttachment color;
    color.view = tex->renderView ? *tex->renderView : tex->view;
    color.loadOp = u"clear";
    color.storeOp = u"store";
    descriptor.colorAttachments.push_back(color);
    HandleGuard passGuard(device_, device_.beginRenderPass(encoderGuard.handle, descriptor));
    device_.end(passGuard.handle);
    passGuard.disarm();
    HandleGuard cmdGuard(device_, device_.finish(encoderGuard.handle));
    encoderGuard.disarm();
    device_.submit({cmdGuard.handle});
    cmdGuard.disarm();
}

}  // namespace libnoisemaker::backend
