#include "core/lang/migration_entries.h"

#include <algorithm>
#include <iterator>
#include <string_view>
#include <vector>

namespace libnoisemaker {
namespace {

using Name = std::u16string_view;

struct Entry {
    Name from;
    Name to;
};

// `renameEffect` and `mergeEffect` entries, in the reference's order.
constexpr Entry kRenames[] = {
    {u"classicNoisedeck.cellRefract", u"filter.cellRefract"},
    {u"classicNoisedeck.coalesce", u"mixer.coalesce"},
    {u"classicNoisedeck.composite", u"mixer.composite"},
    {u"classicNoisedeck.kaleido", u"filter.kaleido"},
    {u"classicNoisedeck.refract", u"filter.refract"},
    {u"classicNoisedeck.noise", u"synth.noise"},
    {u"synth.noise", u"synth.noise"},
    {u"classicNoisedeck.shapes", u"synth.shape"},
    {u"synth.shape", u"synth.shape"},
    {u"classicNoisedeck.cellNoise", u"synth.cell"},
    {u"synth.cell", u"synth.cell"},
};

struct ParamEntry {
    Name op;
    Name from;
    Name to;
};

// `renameParam` entries.
constexpr ParamEntry kParamRenames[] = {
    {u"filter.lighting", u"heightMap", u"heightTex"},
    {u"filter.parallax", u"heightMap", u"heightTex"},
    {u"mixer.alphaMask", u"tex", u"blendTex"},
    {u"mixer.applyMode", u"tex", u"blendTex"},
    {u"mixer.blendMode", u"tex", u"blendTex"},
    {u"mixer.cellSplit", u"tex", u"blendTex"},
    {u"mixer.centerMask", u"tex", u"blendTex"},
    {u"mixer.coalesce", u"tex", u"blendTex"},
    {u"mixer.composite", u"tex", u"blendTex"},
    {u"mixer.distortion", u"tex", u"displacementTex"},
    {u"mixer.focusBlur", u"tex", u"depthTex"},
    {u"mixer.mashup", u"source", u"baseTex"},
    {u"mixer.mashup", u"layer0_tex", u"layer0Tex"},
    {u"mixer.mashup", u"layer1_tex", u"layer1Tex"},
    {u"mixer.mashup", u"layer2_tex", u"layer2Tex"},
    {u"mixer.mashup", u"layer3_tex", u"layer3Tex"},
    {u"mixer.mashup", u"layer4_tex", u"layer4Tex"},
    {u"mixer.mashup", u"layer5_tex", u"layer5Tex"},
    {u"mixer.mashup", u"layer6_tex", u"layer6Tex"},
    {u"mixer.mashup", u"layer7_tex", u"layer7Tex"},
    {u"mixer.patternMix", u"tex", u"blendTex"},
    {u"mixer.shadow", u"tex", u"blendTex"},
    {u"mixer.shapeMask", u"tex", u"blendTex"},
    {u"mixer.split", u"tex", u"blendTex"},
    {u"mixer.thresholdMix", u"tex", u"blendTex"},
    {u"mixer.uvRemap", u"tex", u"uvTex"},
    {u"render.pointsBillboardRender", u"tex", u"spriteTex"},
    {u"synth.cellularAutomata", u"tex", u"seedTex"},
    {u"synth.mnca", u"tex", u"seedTex"},
    {u"synth.navierStokes", u"tex", u"forceTex"},
    {u"synth.reactionDiffusion", u"tex", u"seedTex"},
    {u"synth.remap", u"zone0_tex", u"zone0Tex"},
    {u"synth.remap", u"zone1_tex", u"zone1Tex"},
    {u"synth.remap", u"zone2_tex", u"zone2Tex"},
    {u"synth.remap", u"zone3_tex", u"zone3Tex"},
    {u"synth.remap", u"zone4_tex", u"zone4Tex"},
    {u"synth.remap", u"zone5_tex", u"zone5Tex"},
    {u"synth.remap", u"zone6_tex", u"zone6Tex"},
    {u"synth.remap", u"zone7_tex", u"zone7Tex"},
    {u"synth.subdivide", u"tex", u"colorTex"},
    {u"synth3d.cellularAutomata3d", u"source", u"seedVol"},
    {u"synth3d.cellularAutomata3d", u"geoSource", u"seedGeo"},
    {u"synth3d.heightmap3d", u"tex", u"colorTex"},
    {u"synth3d.reactionDiffusion3d", u"source", u"seedVol"},
    {u"synth3d.reactionDiffusion3d", u"geoSource", u"seedGeo"},
    {u"classicNoisedeck.noise", u"xScale", u"scaleX"},
    {u"classicNoisedeck.noise", u"yScale", u"scaleY"},
    {u"classicNoisedeck.cellNoise", u"smooth", u"cellSmooth"},
};

struct SplitEntry {
    Name fromOp;
    Name fromParam;
    Name toOp;
    Name toParam;
};

// `splitParam` and `splitEffect` entries. A `splitEffect` entry moves no input.
constexpr SplitEntry kSplits[] = {
    {u"classicNoisedeck.noise", u"refractAmt", u"filter.refract", u"amount"},
    {u"classicNoisedeck.noise", u"kaleido", u"filter.kaleido", u"sides"},
    {u"classicNoisedeck.noise", u"metric", u"filter.kaleido", u"metric"},
    {u"classicNoisedeck.noise", u"palette", u"filter.palette", u"index"},
    {u"classicNoisedeck.noise", u"cyclePalette", u"filter.palette", u"rotation"},
    {u"classicNoisedeck.noise", u"rotatePalette", u"filter.palette", u"offset"},
    {u"classicNoisedeck.noise", u"repeatPalette", u"filter.palette", u"repeat"},
    {u"classicNoisedeck.shapes", u"palette", u"filter.palette", u"index"},
    {u"classicNoisedeck.shapes", u"cyclePalette", u"filter.palette", u"rotation"},
    {u"classicNoisedeck.shapes", u"rotatePalette", u"filter.palette", u"offset"},
    {u"classicNoisedeck.shapes", u"repeatPalette", u"filter.palette", u"repeat"},
    {u"classicNoisedeck.cellNoise", u"", u"filter.invert", u""},
    {u"classicNoisedeck.cellNoise", u"palette", u"filter.palette", u"index"},
    {u"classicNoisedeck.cellNoise", u"cyclePalette", u"filter.palette", u"rotation"},
    {u"classicNoisedeck.cellNoise", u"rotatePalette", u"filter.palette", u"offset"},
    {u"classicNoisedeck.cellNoise", u"repeatPalette", u"filter.palette", u"repeat"},
};

bool reaches(Name origin, Name op) {
    if (origin.empty() || op.empty()) return false;
    std::vector<Name> visited{origin};
    for (size_t next = 0; next < visited.size(); ++next) {
        const Name current = visited[next];
        for (const Entry& entry : kRenames) {
            if (entry.from != current) continue;
            if (entry.to == op) return true;
            if (std::find(visited.begin(), visited.end(), entry.to) == visited.end()) visited.push_back(entry.to);
        }
    }
    return false;
}

bool matchesSplit(const SplitEntry& entry, Name origin, Name op) {
    return (entry.fromOp == origin || reaches(origin, entry.fromOp)) && (entry.toOp == op || reaches(entry.toOp, op));
}

// An op and the names before it, newest first.
std::vector<Name> opChain(Name op) {
    std::vector<Name> chain{op};
    for (;;) {
        const Entry* only = nullptr;
        int found = 0;
        for (const Entry& entry : kRenames) {
            if (entry.to != chain.back()) continue;
            only = &entry;
            ++found;
        }
        if (found != 1 || std::find(chain.begin(), chain.end(), only->from) != chain.end()) return chain;
        chain.push_back(only->from);
    }
}

} // namespace

js::JsText drawKeyEffectName(const js::JsText& op) { return js::JsText(JsString(opChain(op).back())); }

js::JsText drawKeyParamName(const js::JsText& op, const js::JsText& param) {
    const std::vector<Name> ops = opChain(op);
    std::vector<Name> seen{Name(param)};
    for (;;) {
        const ParamEntry* only = nullptr;
        int found = 0;
        for (const ParamEntry& entry : kParamRenames) {
            if (entry.to != seen.back() || std::find(ops.begin(), ops.end(), entry.op) == ops.end()) continue;
            only = &entry;
            ++found;
        }
        if (found != 1 || std::find(seen.begin(), seen.end(), only->from) != seen.end()) break;
        seen.push_back(only->from);
    }
    return js::JsText(JsString(seen.back()));
}

js::JsText drawKeySplitParamName(const js::JsText& originOp, const js::JsText& op, const js::JsText& param) {
    for (const SplitEntry& entry : kSplits) {
        if (!entry.toParam.empty() && entry.toParam == Name(param) && matchesSplit(entry, originOp, op)) {
            return drawKeyParamName(originOp, js::JsText(JsString(entry.fromParam)));
        }
    }
    return drawKeyParamName(originOp, param);
}

bool isMergeOrRenameOrigin(const js::JsText& originOp, const js::JsText& op) { return reaches(originOp, op); }

bool isValidSplitOrigin(const js::JsText& originOp, const js::JsText& op) {
    const Name origin(originOp);
    const Name target(op);
    if (origin.empty() || target.empty()) return false;
    return std::any_of(std::begin(kSplits), std::end(kSplits),
                       [&](const SplitEntry& entry) { return matchesSplit(entry, origin, target); });
}

bool isValidDrawOrigin(const js::JsText& originOp, const js::JsText& op) {
    return isMergeOrRenameOrigin(originOp, op) || isValidSplitOrigin(originOp, op);
}

} // namespace libnoisemaker
