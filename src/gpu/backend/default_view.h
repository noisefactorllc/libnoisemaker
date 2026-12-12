#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <stdexcept>

namespace libnoisemaker::backend {

// ViewContext for a pipeline with no scene camera. Matrix storage rounds to
// float at the same points as the reference's Float32Array assignments.
struct DefaultView {
    using Pair = std::array<double, 2>;
    using Matrix = std::array<float, 16>;
    static constexpr double nearPlane = 0.1;
    static constexpr double farPlane = 1000;
    static constexpr double distance = 5;
    static constexpr double tanHalfFov = 0.5773502691896257; // Math.tan(degToRad(60) / 2)

    Matrix view{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -0.0f, -0.0f, -distance, 1};
    Matrix projection{};
    Matrix inverseViewProjection{};

    DefaultView(double width, double height, std::optional<Pair> offset = {}, std::optional<Pair> full = {}) {
        const auto valid = [](double value) { return std::isfinite(value) && value > 0; };
        const bool sized = valid(width) && valid(height);
        const bool tiled = sized && offset && full && std::isfinite((*offset)[0]) && std::isfinite((*offset)[1]) &&
            valid((*full)[0]) && valid((*full)[1]) && (*offset != Pair{0, 0} || *full != Pair{width, height});
        if (tiled) {
            const auto [x, y] = *offset;
            const auto [w, h] = *full;
            const double top = nearPlane * tanHalfFov;
            const double right = top * (w / h);
            const double l = -right + 2 * right * (x / w);
            const double r = -right + 2 * right * ((x + width) / w);
            const double b = -top + 2 * top * (y / h);
            const double t = -top + 2 * top * ((y + height) / h);
            if (!std::isfinite(r - l) || r == l || !std::isfinite(t - b) || t == b)
                throw std::range_error("tileFrustumMatrix bounds are degenerate");
            const double rl = 1 / (r - l), tb = 1 / (t - b);
            projection[0] = static_cast<float>(2 * nearPlane * rl);
            projection[5] = static_cast<float>(2 * nearPlane * tb);
            projection[8] = static_cast<float>((r + l) * rl);
            projection[9] = static_cast<float>((t + b) * tb);
        } else {
            const double aspect = sized ? width / height : 1;
            projection[0] = static_cast<float>((1 / tanHalfFov) / aspect);
            projection[5] = static_cast<float>(1 / tanHalfFov);
        }
        constexpr double nf = 1 / (nearPlane - farPlane);
        projection[10] = static_cast<float>((farPlane + nearPlane) * nf);
        projection[11] = -1;
        projection[14] = static_cast<float>(2 * farPlane * nearPlane * nf);

        // The reference converts the stored GL projection into WebGPU clip space.
        for (size_t i = 0; i < 16; i += 4) {
            projection[i + 1] = -projection[i + 1];
            projection[i + 2] = static_cast<float>((static_cast<double>(projection[i + 2]) + projection[i + 3]) * 0.5);
        }
        Matrix vp{};
        for (size_t col = 0; col < 4; ++col) {
            for (size_t row = 0; row < 4; ++row) {
                double sum = static_cast<double>(projection[row]) * view[col * 4];
                for (size_t k = 1; k < 4; ++k)
                    sum += static_cast<double>(projection[4 * k + row]) * view[col * 4 + k];
                vp[4 * col + row] = static_cast<float>(sum);
            }
        }
        inverseViewProjection = inverse(vp);
    }

private:
    // scene/linalg.js mat4.invert: partial pivoting in double precision.
    static Matrix inverse(const Matrix& input) {
        std::array<std::array<double, 8>, 4> m{};
        for (size_t row = 0; row < 4; ++row) {
            for (size_t col = 0; col < 4; ++col) m[row][col] = input[col * 4 + row];
            m[row][4 + row] = 1;
        }
        for (size_t col = 0; col < 4; ++col) {
            size_t pivot = col;
            for (size_t row = col + 1; row < 4; ++row)
                if (std::abs(m[row][col]) > std::abs(m[pivot][col])) pivot = row;
            std::swap(m[col], m[pivot]);
            const double divisor = m[col][col];
            if (!divisor || !std::isfinite(divisor)) return {};
            for (auto& v : m[col]) v /= divisor;
            for (size_t row = 0; row < 4; ++row) {
                if (row == col) continue;
                const double factor = m[row][col];
                for (size_t j = 0; j < 8; ++j) m[row][j] -= factor * m[col][j];
            }
        }
        Matrix result{};
        for (size_t row = 0; row < 4; ++row) {
            for (size_t col = 0; col < 4; ++col) {
                const float value = static_cast<float>(m[row][col + 4]);
                if (!std::isfinite(value)) return {};
                result[col * 4 + row] = value;
            }
        }
        return result;
    }
};

}  // namespace libnoisemaker::backend
