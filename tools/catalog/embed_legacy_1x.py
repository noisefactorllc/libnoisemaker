#!/usr/bin/env python3
"""Embed tracked immutable legacy 1.x editions and shared WGSL headers as C++ byte arrays."""

import sys
from pathlib import Path


def main() -> None:
    if len(sys.argv) != 3:
        raise SystemExit("usage: embed_legacy_1x.py DATA_DIR OUTPUT_CPP")
    data_dir = Path(sys.argv[1])
    output = Path(sys.argv[2])
    legacy_dir = data_dir / "legacy_1x"
    shared_dir = data_dir / "shared"

    legacy_paths = sorted(p for p in legacy_dir.rglob("*") if p.is_file())
    shared_paths = sorted(p for p in shared_dir.rglob("*.wgsl") if p.is_file())
    if not legacy_paths:
        raise SystemExit(f"No legacy_1x files under {legacy_dir}")
    if not shared_paths:
        raise SystemExit(f"No shared WGSL files under {shared_dir}")

    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("w", encoding="utf-8", newline="\n") as cpp:
        cpp.write('#include "core/catalog/catalog.h"\n\n')
        cpp.write("#include <algorithm>\n\n")
        cpp.write("namespace libnoisemaker {\nnamespace {\n")

        def write_array(sym: str, data: bytes) -> None:
            cpp.write(f"static const unsigned char {sym}[] = {{\n")
            for offset in range(0, len(data), 20):
                cpp.write("  " + ", ".join(f"0x{b:02x}" for b in data[offset:offset + 20]) + ",\n")
            if not data:
                cpp.write("  0x00,\n")
            cpp.write("};\n")

        legacy_entries = []
        for idx, path in enumerate(legacy_paths):
            raw = path.read_bytes().replace(b"\r\n", b"\n")
            sym = f"legacy_file_{idx}"
            write_array(sym, raw)
            rel = path.relative_to(data_dir).as_posix()
            legacy_entries.append((rel, sym, len(raw)))

        shared_entries = []
        for idx, path in enumerate(shared_paths):
            raw = path.read_bytes().replace(b"\r\n", b"\n")
            sym = f"shared_file_{idx}"
            write_array(sym, raw)
            rel = path.relative_to(data_dir).as_posix()
            shared_entries.append((rel, sym, len(raw)))

        legacy_entries.sort(key=lambda item: item[0])
        shared_entries.sort(key=lambda item: item[0])

        cpp.write("static const CatalogFile kLegacy1xFiles[] = {\n")
        for rel, sym, size in legacy_entries:
            cpp.write(f'  {{"{rel}", std::string_view(reinterpret_cast<const char*>({sym}), {size})}},\n')
        cpp.write("};\n")

        cpp.write("static const CatalogFile kSharedWgslFiles[] = {\n")
        for rel, sym, size in shared_entries:
            cpp.write(f'  {{"{rel}", std::string_view(reinterpret_cast<const char*>({sym}), {size})}},\n')
        cpp.write("};\n")

        cpp.write("}  // namespace\n\n")
        cpp.write("std::span<const CatalogFile> legacy_1x_files() { return kLegacy1xFiles; }\n")
        cpp.write("const CatalogFile* legacy_1x_find(std::string_view path) {\n")
        cpp.write("  const auto files = legacy_1x_files();\n")
        cpp.write("  const auto it = std::lower_bound(files.begin(), files.end(), path,\n")
        cpp.write("                                   [](const CatalogFile& file, std::string_view key) {\n")
        cpp.write("                                     return file.path < key;\n")
        cpp.write("                                   });\n")
        cpp.write("  return it != files.end() && it->path == path ? &*it : nullptr;\n")
        cpp.write("}\n\n")
        cpp.write("std::span<const CatalogFile> shared_wgsl_files() { return kSharedWgslFiles; }\n")
        cpp.write("const CatalogFile* shared_wgsl_find(std::string_view path) {\n")
        cpp.write("  const auto files = shared_wgsl_files();\n")
        cpp.write("  const auto it = std::lower_bound(files.begin(), files.end(), path,\n")
        cpp.write("                                   [](const CatalogFile& file, std::string_view key) {\n")
        cpp.write("                                     return file.path < key;\n")
        cpp.write("                                   });\n")
        cpp.write("  return it != files.end() && it->path == path ? &*it : nullptr;\n")
        cpp.write("}\n")
        cpp.write("}  // namespace libnoisemaker\n")

    print(f"LEGACY_1X EMBED: {len(legacy_entries)} legacy files, {len(shared_entries)} shared WGSL files")


if __name__ == "__main__":
    main()
