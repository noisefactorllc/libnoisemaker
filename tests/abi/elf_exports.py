#!/usr/bin/env python3
"""Check that the shared noisemaker_core library exports only the documented API.

usage: elf_exports.py libnoisemaker_core.so include/noisemaker

The documented API is what the installed headers declare: the C functions
core.h declares with NM_API, and the classes and functions core.hpp and
value.hpp declare with NM_CXX_API. The ELF dynamic symbol table must hold
exactly these names plus the metadata the compiler emits for the C++ API and
for the standard library entities the documented headers instantiate:

- each unmangled export is an NM_API function of core.h, and each of those
  is exported;
- each mangled export demangles to a member of an NM_CXX_API class in
  namespace libnoisemaker or libnoisemaker::json, including the members the
  compiler generates for it, to an NM_CXX_API free function of those
  namespaces, or to the typeinfo, vtable or thunk metadata of one of those
  documented entities;
- the only non-documented exports are the weak typeinfo, typeinfo-name and
  vtable metadata of the std:: entities the documented headers
  instantiate: weak metadata the C++ runtime unifies across shared
  libraries, and never a function or variable a consumer can bind to;
- each NM_CXX_API class and free function is exported, and each exported
  member is declared in its class.

The check removes each NM_API and NM_CXX_API marking in turn from a copy of
the headers and requires the same symbol table to fail against it, so the
check cannot pass without reading the markings. A strong (GLOBAL) export
that is not documented API is always a failure.
Exits 1 and lists each failure.
"""

import re
import struct
import subprocess
import sys
from pathlib import Path

C_FUNCTION = re.compile(r"\bNM_API\s[^;(]*?\b(nm_\w+)\s*\(")
CXX_CLASS = re.compile(r"\bclass\s+NM_CXX_API\s+(\w+)")
CXX_FUNCTION = re.compile(r"\bNM_CXX_API\s+[^;{]*?\b(\w+)\s*\(")
SHT_DYNSYM = 11
# The bindings an exported symbol carries. GNU_UNIQUE marks the one-instance
# symbols of inline functions and local statics; GNU emits it for the std::
# entities the documented headers instantiate.
STB_GLOBAL, STB_WEAK, STB_GNU_UNIQUE = 1, 2, 10
# The metadata names c++filt writes before the entity a symbol stands for.
METADATA = ("vtable for ", "typeinfo for ", "typeinfo name for ",
            "construction vtable for ", "VTT for ", "non-virtual thunk to ",
            "virtual thunk to ", "guard variable for ", "reference temporary for ")
# c++filt annotates compiler-generated members with a bracketed note, and the
# inline ABI namespace with an [abi:cxx11] tag inside the path.
ANNOTATION = re.compile(r"\s*\[[^]]*\]\s*$")
ABI_TAG = re.compile(r"\[abi:[^\]]*\]")


def dynamic_symbols(library):
    """The (name, binding) of every defined dynamic symbol of an ELF image."""
    data = Path(library).read_bytes()
    if data[:4] != b"\x7fELF":
        raise SystemExit(f"{library} is not an ELF image")
    if data[4] != 2:
        raise SystemExit(f"{library}: only 64-bit ELF images are supported")
    shoff, = struct.unpack_from("<Q", data, 0x28)
    shentsize, shnum = struct.unpack_from("<HH", data, 0x3A)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + shentsize * index)
                for index in range(shnum)]
    symbols = {}
    for section in sections:
        if section[1] != SHT_DYNSYM:
            continue
        offset, size, link = section[4], section[5], section[6]
        entsize = section[9] or 24
        strings = sections[link]
        names = data[strings[4]:strings[4] + strings[5]]
        for position in range(offset, offset + size, entsize):
            name, info, other, shndx = struct.unpack_from("<IBBH", data, position)
            if shndx == 0 or name == 0:
                continue
            binding, visibility = info >> 4, other & 3
            if binding == 0 or visibility in (1, 2):  # LOCAL, INTERNAL, HIDDEN
                continue
            text = names[name:names.index(b"\0", name)].decode("ascii")
            strength = {STB_GLOBAL: 2, STB_GNU_UNIQUE: 1, STB_WEAK: 0}.get(binding)
            if strength is None:
                raise SystemExit(f"{library}: unknown symbol binding {binding}")
            # One name can appear twice when a symbol has an alias; the
            # strongest binding is the one a consumer resolves to.
            if text not in symbols or strength > symbols[text][0]:
                symbols[text] = (strength, binding)
        break
    return [(name, binding) for name, (_, binding) in symbols.items()]


def namespace_at(text, position):
    """The nested namespace, "json" or "", that encloses a header position."""
    opened = text.rfind("namespace json {", 0, position)
    return "json" if opened != -1 and text.rfind("// namespace json", 0, position) < opened else ""


def declarations(headers):
    """C functions, and C++ classes and functions keyed by (namespace, name),
    with each class's body."""
    c_api = set(C_FUNCTION.findall(headers["core.h"]))
    classes, functions = {}, set()
    for file in ("core.hpp", "value.hpp"):
        text = headers[file]
        for match in CXX_CLASS.finditer(text):
            end = text.find("\n};", match.end())
            classes[(namespace_at(text, match.start()), match.group(1))] = text[match.end():end]
        for match in CXX_FUNCTION.finditer(text):
            if not text[match.start():match.end()].startswith("NM_CXX_API class"):
                functions.add((namespace_at(text, match.start()), match.group(1)))
    return c_api, classes, functions


def demangle(names):
    run = subprocess.run(["c++filt"], input="\n".join(names), capture_output=True, text=True)
    if run.returncode != 0:
        raise SystemExit(f"c++filt failed: {run.stderr.strip()}")
    return run.stdout.splitlines()


def is_std_root(name):
    """Whether a mangled name is rooted in std:: or __gnu_cxx::, whatever
    the modifiers and metadata prefixes before its first component."""
    rest = name[2:]
    while rest and rest[0] in "NKTLVZ":
        rest = rest[1:]
    return rest.startswith(("St", "N9__gnu_cxx", "9__gnu_cxx"))


def members_of(text):
    """The (namespace, owner class, member) a demangled function path names;
    a free function has no owner."""
    parts = text.split("(", 1)[0].split("::")
    if parts[0] != "libnoisemaker":
        return "", None, parts[0]
    parts = parts[1:]
    namespace = ""
    if parts and parts[0] == "json":
        namespace, parts = "json", parts[1:]
    if len(parts) == 1:
        return namespace, None, parts[0]
    return namespace, parts[-2], parts[-1]


def problems(exports, headers):
    c_api, classes, functions = declarations(headers)
    documented = {name for _, name in classes} | {name for _, name in functions}
    found, seen_classes, seen_functions = [], set(), set()
    mangled = [name for name, _ in exports if name.startswith("_Z")]
    demangled = dict(zip(mangled, demangle(mangled)))
    for name, binding in exports:
        if not name.startswith("_Z"):
            if name not in c_api:
                found.append(f"{name}: not an NM_API function of core.h")
            continue
        text = ABI_TAG.sub("", ANNOTATION.sub("", demangled[name]).strip())
        prefix = next((prefix for prefix in METADATA if text.startswith(prefix)), None)
        if prefix:
            target = text[len(prefix):]
            if target.startswith(("std::", "__gnu_cxx::")):
                # Weak RTTI metadata the C++ runtime unifies across shared
                # libraries. A std:: function or variable can never export.
                kind = prefix.strip()
                if kind.endswith(" for"):
                    kind = kind[:-4]
                if kind not in ("vtable", "typeinfo", "typeinfo name",
                                "construction vtable", "VTT"):
                    found.append(f"{name}: std:: {prefix.strip()} export")
                elif binding == STB_GLOBAL:
                    found.append(f"{name}: strong std:: metadata export")
                continue
            entity = re.match(r"libnoisemaker(?:::json)?::(\w+)", target)
            if entity and entity.group(1) in documented:
                continue
            found.append(f"{name}: metadata of {target}, not a documented entity")
            continue
        if is_std_root(name):
            found.append(f"{name}: std:: export, not part of the documented API")
            continue
        namespace, owner, member = members_of(text)
        if owner is None:
            seen_functions.add((namespace, member))
            if (namespace, member) not in functions:
                found.append(f"{name}: {member} is not an NM_CXX_API function")
            continue
        seen_classes.add((namespace, owner))
        if (namespace, owner) not in classes:
            found.append(f"{name}: class {owner} is not NM_CXX_API")
        elif not re.search(rf"\b{re.escape(member.lstrip('~'))}\s*\(",
                           classes[(namespace, owner)]):
            found.append(f"{name}: {owner}::{member} is not declared in its class")
    for missing in sorted(c_api - {name for name, _ in exports}):
        found.append(f"{missing}: declared NM_API but not exported")
    for namespace, missing in sorted(set(classes) - seen_classes):
        found.append(f"class {missing}: declared NM_CXX_API but not exported")
    for namespace, missing in sorted(functions - seen_functions):
        found.append(f"{missing}: declared NM_CXX_API but not exported")
    return found


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__.strip().splitlines()[2])
    exports = dynamic_symbols(sys.argv[1])
    include = Path(sys.argv[2])
    headers = {name: (include / name).read_text(encoding="utf-8") for name in ("core.h", "core.hpp", "value.hpp")}
    failures = problems(exports, headers)
    print(f"{len(exports)} exports, {sum(not name.startswith('_Z') for name, _ in exports)} C")

    # Each marking removed must make the same exports fail.
    markings = 0
    for file, text in headers.items():
        for match in re.finditer(r"\bNM_API\b(?!\s*__)|\bNM_CXX_API\b", text):
            line = text[text.rfind("\n", 0, match.start()) + 1:text.find("\n", match.end())]
            if line.lstrip().startswith("#"):
                continue
            markings += 1
            stripped = dict(headers)
            stripped[file] = text[:match.start()] + text[match.end():]
            if not problems(exports, stripped):
                failures.append(f"{file}: removing the marking in '{line.strip()}' does not fail the check")
    if markings == 0:
        failures.append("no NM_API or NM_CXX_API marking found in the headers")
    print(f"{markings} markings, each removal fails the check")

    for failure in failures:
        print(f"FAIL {failure}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
