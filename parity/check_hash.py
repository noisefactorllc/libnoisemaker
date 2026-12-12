"""Read the pinned hash vectors back from the native WebGPU shader path."""

import json
import os
import struct
import subprocess
import tempfile
from pathlib import Path

from PIL import Image


def expressions(vectors):
    def vector(values, kind):
        suffix = {"u32": "u", "i32": "i", "f32": "f"}[kind]
        return f"vec{len(values)}<{kind}>(" + ", ".join(f"{n}{suffix}" for n in values) + ")"

    for row in vectors["hash_u32"]:
        call = f'nm_hash_u32({row["input"]}u)'
        yield call, row["output"]
        yield f"bitcast<u32>(nm_hash_to_unorm({call}))", struct.unpack("<I", struct.pack("<f", row["unorm"]))[0]
    for name in ("hash_uvec2", "hash_uvec3", "hash_uvec4", "pcg3d"):
        for row in vectors[name]:
            call = f'nm_{name}({vector(row["input"], "u32")})'
            if name == "pcg3d":
                for component, value in zip("xyz", row["output"], strict=True):
                    yield f"{call}.{component}", value
            else:
                yield call, row["output"]
    for size, lattice in [(2, "lattice_floor2"), (3, "lattice_ivec3")]:
        for row in vectors[f"cell_hash{size}"]:
            yield f'nm_cell_hash{size}({vector(row["cell"], "i32")}, {row["seed"]}u)', row["output"]
        for row in vectors[lattice]:
            cell = f'nm_lattice_ivec{size}({vector(row["coord"], "f32")})'
            yield f'nm_cell_hash{size}({cell}, {row["seed"]}u)', row["output"]
    for row in vectors["seed_u32"]:
        yield f'nm_seed_u32(bitcast<i32>({row["input"] & 0xffffffff}u))', row["output"]
    for row in vectors["rand_u32"]:
        yield f'nm_rand_u32({row["seed"]}u, {row["index"]}u)', row["output"]
    for row in vectors["rand_f32"]:
        yield f'bitcast<u32>(nm_rand_f32({row["seed"]}u, {row["index"]}u))', row["f32_bits"]
    for row in vectors["lattice_i32"]:
        yield f'bitcast<u32>(nm_lattice_i32({row["input"]}f))', row["u32_bits"]


def check_hash(renderer, reference):
    vectors = json.loads((reference / "shaders/tests/fixtures/w25/hash-bitexact.json").read_bytes())
    probes = list(expressions(vectors))
    cases = "\n".join(f"case {i}u: {{ h = {call}; }}" for i, (call, _) in enumerate(probes))
    shader = """#include "shared/hash.wgsl"
@fragment
fn main(@builtin(position) pos: vec4<f32>) -> @location(0) vec4<f32> {
    var h: u32;
    switch u32(pos.x) {
""" + cases + """
        default: { h = 0u; }
    }
    return vec4<f32>(vec4<u32>(h, h >> 8u, h >> 16u, h >> 24u) & vec4<u32>(255u)) / 255.0;
}
"""
    graph = {"programs": {"hash": {"wgsl": shader}}, "renderSurface": "o0", "textures": {}, "allocations": {},
             "passes": [{"id": "pass_0", "program": "hash", "inputs": {}, "outputs": {"fragColor": "global_o0"}}]}
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / "hash.graph.json"
        output = Path(directory) / "hash.png"
        source.write_text(json.dumps(graph))
        subprocess.run([renderer, "render", "--graph", str(source), "--out", str(output),
                        "--width", str(len(probes)), "--height", "1", "--frames", "1"], check=True)
        with Image.open(output) as pixels:
            if pixels.size != (len(probes), 1) or pixels.mode != "RGBA":
                raise ValueError(f"wrong hash capture: {pixels.size} {pixels.mode}")
            values = struct.unpack(f"<{len(probes)}I", pixels.tobytes())
        for (call, expected), actual in zip(probes, values, strict=True):
            if actual != expected:
                raise ValueError(f"{call}: expected {expected:#010x}, rendered {actual:#010x}")
    print(f"WGSL hash: {len(probes)} bit-exact results")


if __name__ == "__main__":
    check_hash(os.environ["NM_RENDER"], Path(os.environ["NM_REFERENCE_ROOT"]))
