#include "gpu/backend/default_view.h"

#include <cstdio>
#include <cstdlib>

namespace {
using libnoisemaker::backend::DefaultView;

void check(bool ok, const char* description) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", description);
        std::exit(1);
    }
}
}  // namespace

int main() {
    // ViewContext.latch(...).writeGlobals({}, 'webgpu') for the standalone pipeline.
    const DefaultView full(320, 180);
    check(full.view[14] == -5 && full.tanHalfFov == 0.5773502691896257, "default camera");
    check(std::signbit(full.view[12]) && std::signbit(full.view[13]) && std::signbit(full.projection[9]) &&
          std::signbit(full.inverseViewProjection[9]), "the full view preserves signed zero");
    check(full.projection[0] == 0.9742785692214966 && full.projection[5] == -1.7320507764816284 &&
          full.projection[10] == -1.000100016593933 && full.projection[14] == -0.10001000016927719,
          "WebGPU clip space");
    check(full.inverseViewProjection[10] == -49.99510192871094 && full.inverseViewProjection[15] == 10.000020027160645,
          "the inverse uses the rounded view projection");
    const DefaultView tile(320, 180, DefaultView::Pair{14, 23}, DefaultView::Pair{1024, 800});
    check(std::signbit(tile.inverseViewProjection[1]), "the tile preserves signed zero");
    check(tile.projection[8] == -2.112499952316284 && tile.projection[9] == 3.1888887882232666,
          "tile frustum from the bottom-left offset");
    check(tile.inverseViewProjection[8] == 5.505501690095116e-7 &&
          tile.inverseViewProjection[13] == -0.4142484962940216, "off-axis inverse projection");
    check(DefaultView(320, 180, DefaultView::Pair{0, 0}, DefaultView::Pair{320, 180}).projection == full.projection,
          "a tile covering the frame uses the full projection");
    check(DefaultView(0, 0).projection == DefaultView(1, 1).projection, "invalid dimensions use a square view");
    return 0;
}
