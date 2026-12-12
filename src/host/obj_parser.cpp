#include "obj_parser.h"
#include "core/value/js_math.h"
#include "core/value/js_number.h"
#include "core/value/parse_double.h"


#include <algorithm>
#include <charconv>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string_view>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <unordered_map>

namespace libnoisemaker {

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

bool isAsciiDigit(char16_t c) {
    return c >= u'0' && c <= u'9';
}

// reference parseFiniteFloat's value: non-finite numbers, +0 and -0 all
// become +0.
double finiteOrZero(double value) {
    return std::isfinite(value) && value != 0.0 ? value : 0.0;
}

// Decimal digits -> value, saturating far above any array length or
// exponent that matters (2^53 is exact; larger values only need to stay
// larger).
double accumulateDigits(std::u16string_view digits) {
    double value = 0.0;
    for (const char16_t c : digits) {
        if (value < 9007199254740992.0) {
            value = value * 10.0 + static_cast<double>(c - u'0');
        } else {
            value = 9007199254740992.0 * 10.0;
        }
    }
    return value;
}

// parseFloat(token) for a token with no whitespace.
double jsParseFloat(std::u16string_view token) { return js::parseFloatPrefix(token); }

// parseInt(token, 10) for a token with no whitespace: optional sign, then
// the longest run of ASCII digits; NaN when there are none.
double jsParseInt(std::u16string_view token) {
    std::size_t i = 0;
    bool negative = false;
    if (i < token.size() && (token[i] == u'+' || token[i] == u'-')) {
        negative = token[i] == u'-';
        ++i;
    }
    const std::size_t start = i;
    while (i < token.size() && isAsciiDigit(token[i])) ++i;
    if (i == start) {
        return kNaN;
    }
    const double value = accumulateDigits(token.substr(start, i - start));
    return negative ? -value : value;
}

// reference resolveObjIndex: 1-based when positive, relative to the elements
// read so far when negative, -1 for a missing, non-numeric or zero field.
double resolveObjIndex(std::u16string_view token, std::size_t count) {
    const double raw = jsParseInt(token);
    if (std::isnan(raw) || raw == 0.0) return -1.0;
    return raw > 0.0 ? raw - 1.0 : static_cast<double>(count) + raw;
}

bool indexInRange(double index, std::size_t size) {
    return index >= 0.0 && index < static_cast<double>(size);
}

// Math.round: nearest integer, ties toward +Infinity. x - floor(x) is exact
// for every finite double, so the tie test is exact too.
double jsRound(double x) {
    const double floored = std::floor(x);
    const double fraction = x - floored;
    return fraction >= 0.5 ? floored + 1.0 : floored;
}

struct FaceVertex {
    double vIdx;
    double vtIdx;
    double vnIdx;
};

// Position key of computeFaceNormals: `${round(x)},${round(y)},${round(z)}`
// with round(v) = Math.round(v * 10000) / 10000, or v itself from 1e11 up,
// where a double no longer holds 1e-4 steps. Number-to-string is injective except that -0 and +0 both print "0", and no key component can
// be NaN, so the bit patterns with -0 folded into +0 are an equivalent key.
struct PositionKey {
    std::array<std::uint64_t, 3> bits;
    bool operator==(const PositionKey& other) const { return bits == other.bits; }
};

struct PositionKeyHash {
    std::size_t operator()(const PositionKey& key) const {
        std::uint64_t h = 1469598103934665603ULL;
        for (const std::uint64_t b : key.bits) {
            h ^= b;
            h *= 1099511628211ULL;
        }
        return static_cast<std::size_t>(h);
    }
};

std::uint64_t keyComponentBits(double v) {
    double rounded = !std::isfinite(v) || std::fabs(v) >= 1e11 ? v : jsRound(v * 10000.0) / 10000.0;
    if (rounded == 0.0) rounded = 0.0; // -0 prints as "0"
    std::uint64_t bits = 0;
    std::memcpy(&bits, &rounded, sizeof(bits));
    return bits;
}

struct NormalAccumulator {
    double nx = 0.0;
    double ny = 0.0;
    double nz = 0.0;
};

// reference computeFaceNormals: per-triangle normal (b - a) x (c - a) of the
// stored (v0, v2, v1) order, rounded to Float32 as the reference's
// Float32Array faceNormals, then averaged over every vertex that shares a
// rounded position. A degenerate triangle adds nothing, and a vertex with its
// own file normal keeps it.
void computeFaceNormals(const std::vector<double>& positions, std::vector<double>& normals,
                        const std::vector<bool>& hasExplicitNormal) {
    constexpr double kNormalEpsilon = 1e-12;
    const auto largest = [](double x, double y, double z) {
        return std::max({std::fabs(x), std::fabs(y), std::fabs(z)});
    };
    const std::size_t vertexCount = positions.size() / 3;
    const std::size_t triangleCount = vertexCount / 3;

    std::vector<float> faceNormals(triangleCount * 3);
    for (std::size_t tri = 0; tri < triangleCount; ++tri) {
        const std::size_t i0 = tri * 9;
        const std::size_t i1 = i0 + 3;
        const std::size_t i2 = i0 + 6;

        const double ax = positions[i0], ay = positions[i0 + 1], az = positions[i0 + 2];
        const double bx = positions[i1], by = positions[i1 + 1], bz = positions[i1 + 2];
        const double cx = positions[i2], cy = positions[i2 + 1], cz = positions[i2 + 2];

        double e1x = bx - ax, e1y = by - ay, e1z = bz - az;
        double e2x = cx - ax, e2y = cy - ay, e2z = cz - az;
        if (!std::isfinite(e1x) || !std::isfinite(e1y) || !std::isfinite(e1z) ||
            !std::isfinite(e2x) || !std::isfinite(e2y) || !std::isfinite(e2z)) {
            const double scale = std::max({largest(ax, ay, az), largest(bx, by, bz), largest(cx, cy, cz)});
            e1x = bx / scale - ax / scale;
            e1y = by / scale - ay / scale;
            e1z = bz / scale - az / scale;
            e2x = cx / scale - ax / scale;
            e2y = cy / scale - ay / scale;
            e2z = cz / scale - az / scale;
        }
        const double max1 = largest(e1x, e1y, e1z);
        const double max2 = largest(e2x, e2y, e2z);
        if (max1 > 0) { e1x /= max1; e1y /= max1; e1z /= max1; }
        if (max2 > 0) { e2x /= max2; e2y /= max2; e2z /= max2; }

        double nx = e1y * e2z - e1z * e2y;
        double ny = e1z * e2x - e1x * e2z;
        double nz = e1x * e2y - e1y * e2x;

        const double len = js::hypot(nx, ny, nz);
        if (std::isfinite(len) && len > kNormalEpsilon) {
            nx /= len;
            ny /= len;
            nz /= len;
        } else {
            nx = 0.0;
            ny = 0.0;
            nz = 0.0;
        }

        faceNormals[tri * 3] = static_cast<float>(nx);
        faceNormals[tri * 3 + 1] = static_cast<float>(ny);
        faceNormals[tri * 3 + 2] = static_cast<float>(nz);
    }

    std::unordered_map<PositionKey, std::size_t, PositionKeyHash> keyIndex;
    std::vector<NormalAccumulator> accumulators;
    std::vector<std::size_t> vertexKey(vertexCount);
    for (std::size_t v = 0; v < vertexCount; ++v) {
        const PositionKey key{{keyComponentBits(positions[v * 3]),
                               keyComponentBits(positions[v * 3 + 1]),
                               keyComponentBits(positions[v * 3 + 2])}};
        const auto inserted = keyIndex.emplace(key, accumulators.size());
        if (inserted.second) {
            accumulators.push_back(NormalAccumulator{});
        }
        const std::size_t index = inserted.first->second;
        vertexKey[v] = index;

        // faceNormals holds Float32 values; triangles cover every vertex.
        const std::size_t triIdx = v / 3;
        NormalAccumulator& acc = accumulators[index];
        acc.nx += static_cast<double>(faceNormals[triIdx * 3]);
        acc.ny += static_cast<double>(faceNormals[triIdx * 3 + 1]);
        acc.nz += static_cast<double>(faceNormals[triIdx * 3 + 2]);
    }

    for (NormalAccumulator& acc : accumulators) {
        const double len = js::hypot(acc.nx, acc.ny, acc.nz);
        if (std::isfinite(len) && len > kNormalEpsilon) {
            acc.nx /= len;
            acc.ny /= len;
            acc.nz /= len;
        } else {
            acc.nx = 0.0;
            acc.ny = 0.0;
            acc.nz = 1.0;
        }
    }

    for (std::size_t v = 0; v < vertexCount; ++v) {
        if (hasExplicitNormal[v]) continue;
        const NormalAccumulator& acc = accumulators[vertexKey[v]];
        normals[v * 3] = acc.nx;
        normals[v * 3 + 1] = acc.ny;
        normals[v * 3 + 2] = acc.nz;
    }
}

// reference `vn`: the unit vector, or none for a zero or non-finite one.
std::optional<std::array<double, 3>> unitNormal(double x, double y, double z) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return std::nullopt;
    const double scale = std::max({std::fabs(x), std::fabs(y), std::fabs(z)});
    if (!(scale > 0)) return std::nullopt;
    x /= scale;
    y /= scale;
    z /= scale;
    const double len = js::hypot(x, y, z);
    return std::array<double, 3>{x / len, y / len, z / len};
}

std::vector<float> toFloat32(const std::vector<double>& values) {
    std::vector<float> out(values.size());
    for (std::size_t i = 0; i < values.size(); ++i) {
        out[i] = static_cast<float>(values[i]);
    }
    return out;
}

} // namespace

ObjMeshData parseOBJ(const JsString& objText) {
    std::vector<std::array<double, 3>> rawPositions;
    std::vector<std::optional<std::array<double, 3>>> rawNormals;
    std::vector<std::array<double, 2>> rawUVs;

    std::vector<double> positions;
    std::vector<double> normals;
    std::vector<double> uvs;
    std::vector<bool> hasExplicitNormal;

    const auto addVertex = [&](const FaceVertex& v) {
        if (indexInRange(v.vIdx, rawPositions.size())) {
            const auto& p = rawPositions[static_cast<std::size_t>(v.vIdx)];
            positions.insert(positions.end(), p.begin(), p.end());
        } else {
            positions.insert(positions.end(), {0.0, 0.0, 0.0});
        }
        const bool explicitNormal = indexInRange(v.vnIdx, rawNormals.size()) &&
            rawNormals[static_cast<std::size_t>(v.vnIdx)].has_value();
        if (explicitNormal) {
            const auto& nrm = *rawNormals[static_cast<std::size_t>(v.vnIdx)];
            normals.insert(normals.end(), nrm.begin(), nrm.end());
        } else {
            normals.insert(normals.end(), {0.0, 0.0, 1.0});
        }
        hasExplicitNormal.push_back(explicitNormal);
        if (indexInRange(v.vtIdx, rawUVs.size())) {
            const auto& uv = rawUVs[static_cast<std::size_t>(v.vtIdx)];
            uvs.insert(uvs.end(), uv.begin(), uv.end());
        } else {
            uvs.insert(uvs.end(), {0.0, 0.0});
        }
    };

    const std::u16string_view text(objText);
    std::vector<std::u16string_view> parts;
    std::vector<FaceVertex> faceVerts;
    std::size_t lineStart = 0;
    while (lineStart <= text.size()) {
        // objText.split('\n'): only LF separates lines.
        std::size_t lineEnd = text.find(u'\n', lineStart);
        if (lineEnd == std::u16string_view::npos) lineEnd = text.size();

        // A `#` starts a comment anywhere on the line; then trim().
        std::size_t b = lineStart;
        std::size_t e = std::min(lineEnd, text.find(u'#', lineStart));
        while (b < e && js::isWhiteSpaceOrLineTerminator(text[b])) ++b;
        while (e > b && js::isWhiteSpaceOrLineTerminator(text[e - 1])) --e;
        const std::u16string_view line = text.substr(b, e - b);
        lineStart = lineEnd + 1;

        if (line.empty()) continue;

        // line.split(/\s+/) on a trimmed, non-empty line.
        parts.clear();
        std::size_t tokenStart = 0;
        for (std::size_t k = 0; k <= line.size(); ++k) {
            if (k == line.size() || js::isWhiteSpaceOrLineTerminator(line[k])) {
                if (k > tokenStart) parts.push_back(line.substr(tokenStart, k - tokenStart));
                tokenStart = k + 1;
            }
        }

        const std::u16string_view cmd = parts[0];
        const auto numberAt = [&](std::size_t index) {
            return index < parts.size() ? jsParseFloat(parts[index]) : kNaN;
        };

        if (cmd == u"v") {
            rawPositions.push_back({finiteOrZero(numberAt(1)), finiteOrZero(numberAt(2)), finiteOrZero(numberAt(3))});
        } else if (cmd == u"vn") {
            rawNormals.push_back(unitNormal(numberAt(1), numberAt(2), numberAt(3)));
        } else if (cmd == u"vt") {
            rawUVs.push_back({finiteOrZero(numberAt(1)), finiteOrZero(numberAt(2))});
        } else if (cmd == u"f") {
            faceVerts.clear();
            for (std::size_t i = 1; i < parts.size(); ++i) {
                // parts[i].split('/'): the first three fields, empty when absent.
                std::array<std::u16string_view, 3> fields;
                std::size_t fieldStart = 0;
                std::size_t fieldIndex = 0;
                const std::u16string_view part = parts[i];
                for (std::size_t k = 0; k <= part.size() && fieldIndex < 3; ++k) {
                    if (k == part.size() || part[k] == u'/') {
                        fields[fieldIndex] = part.substr(fieldStart, k - fieldStart);
                        ++fieldIndex;
                        fieldStart = k + 1;
                    }
                }
                faceVerts.push_back({resolveObjIndex(fields[0], rawPositions.size()),
                                     resolveObjIndex(fields[1], rawUVs.size()),
                                     resolveObjIndex(fields[2], rawNormals.size())});
            }

            // Fan triangulation, reversed winding (OBJ CW to OpenGL CCW).
            for (std::size_t i = 1; i + 1 < faceVerts.size(); ++i) {
                addVertex(faceVerts[0]);
                addVertex(faceVerts[i + 1]);
                addVertex(faceVerts[i]);
            }
        }
    }

    const std::ptrdiff_t vertexCount = static_cast<std::ptrdiff_t>(positions.size() / 3);
    if (std::find(hasExplicitNormal.begin(), hasExplicitNormal.end(), false) != hasExplicitNormal.end()) {
        computeFaceNormals(positions, normals, hasExplicitNormal);
    }

    ObjMeshData mesh;
    mesh.positions = toFloat32(positions);
    mesh.normals = toFloat32(normals);
    mesh.uvs = toFloat32(uvs);
    mesh.vertexCount = vertexCount;
    return mesh;
}

ObjMeshData loadOBJ(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Failed to load OBJ: cannot open file");
    const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (file.bad()) throw std::runtime_error("Failed to load OBJ: cannot read file");
    JsString text = utf8_to_js(bytes);
    if (!text.empty() && text.front() == u'\ufeff') text.erase(text.begin());
    return parseOBJ(text);
}

PackedMeshData packMeshDataForTextures(const ObjMeshData& mesh, int texWidth, int texHeight) {
    if (texWidth < 0 || texHeight < 0) {
        throw std::invalid_argument("packMeshDataForTextures: texture dimensions must not be negative");
    }
    const std::ptrdiff_t maxVertices = static_cast<std::ptrdiff_t>(texWidth) * static_cast<std::ptrdiff_t>(texHeight);
    const std::ptrdiff_t vertexCount = mesh.vertexCount;

    if (vertexCount > maxVertices) {
        std::cerr << "[OBJ] Mesh has " << vertexCount << " vertices, but texture can only hold "
                  << maxVertices << ". Truncating.\n";
    }

    const std::ptrdiff_t usedVertices = std::min(vertexCount, maxVertices);
    const std::size_t pixelCount = static_cast<std::size_t>(maxVertices);

    PackedMeshData packed;
    packed.positionData.assign(pixelCount * 4, 0.0f);
    packed.normalData.assign(pixelCount * 4, 0.0f);
    packed.uvData.assign(pixelCount * 4, 0.0f);

    for (std::ptrdiff_t v = 0; v < usedVertices; ++v) {
        const std::size_t i = static_cast<std::size_t>(v);
        const std::size_t pi = i * 4;
        const std::size_t vi3 = i * 3;
        const std::size_t vi2 = i * 2;

        packed.positionData[pi] = mesh.positions[vi3];
        packed.positionData[pi + 1] = mesh.positions[vi3 + 1];
        packed.positionData[pi + 2] = mesh.positions[vi3 + 2];
        packed.positionData[pi + 3] = 1.0f;

        packed.normalData[pi] = mesh.normals[vi3];
        packed.normalData[pi + 1] = mesh.normals[vi3 + 1];
        packed.normalData[pi + 2] = mesh.normals[vi3 + 2];

        packed.uvData[pi] = mesh.uvs[vi2];
        packed.uvData[pi + 1] = mesh.uvs[vi2 + 1];
    }

    packed.vertexCount = static_cast<int>(usedVertices);
    return packed;
}

} // namespace libnoisemaker
