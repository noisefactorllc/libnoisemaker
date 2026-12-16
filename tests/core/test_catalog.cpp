#include "check.h"
#include "core/catalog/catalog.h"
#include "core/value/json.h"
#include <noisemaker/core.h>

#include "catalog_version.h"

#include <string_view>

int main() {
    const libnoisemaker::CatalogFile* file = libnoisemaker::catalog_find("effects/synth/noise.json");
    NM_CHECK(file != nullptr);
    libnoisemaker::json::parse(file->bytes);
    NM_CHECK(libnoisemaker::catalog_files().size() == NM_CATALOG_FILE_COUNT);
    NM_CHECK(std::string_view(nm_engine_version()) == "2.0.0-pre.27");
    NM_CHECK(libnoisemaker::catalog_find("effects/unknown/nope.json") == nullptr);
    // The catalog is in the byte order that catalog_find() searches.
    for (const libnoisemaker::CatalogFile& entry : libnoisemaker::catalog_files()) {
        NM_CHECK(libnoisemaker::catalog_find(entry.path) == &entry);
    }
    return 0;
}
