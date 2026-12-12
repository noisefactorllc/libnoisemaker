import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
MODULE_URL = (ROOT / "tools" / "catalog" / "shader-includes.mjs").as_uri()


def run_expand(source: str, shared_root: pathlib.Path) -> subprocess.CompletedProcess:
    script = f"""
import {{ expandShaderIncludes }} from {MODULE_URL!r};
const out = expandShaderIncludes(process.argv[1], process.argv[2]);
process.stdout.write(out);
"""
    return subprocess.run(
        ["node", "--input-type=module", "-e", script, source, str(shared_root)],
        capture_output=True,
        text=True,
        check=False,
    )


class TestBuildCatalogIncludes(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.shared = pathlib.Path(self.tmp.name) / "shared"
        self.shared.mkdir()
        (self.shared / "hash.glsl").write_text("float nm_hash(float x) { return fract(x); }\n", encoding="utf-8")
        (self.shared / "nested.glsl").write_text('#include "shared/hash.glsl"\nfloat nm_nested(float x) { return nm_hash(x); }\n', encoding="utf-8")
        (self.shared / "cycle_a.glsl").write_text('#include "shared/cycle_b.glsl"\n', encoding="utf-8")
        (self.shared / "cycle_b.glsl").write_text('#include "shared/cycle_a.glsl"\n', encoding="utf-8")
        (self.shared / "bad_version.glsl").write_text("#version 300 es\nfloat f() { return 1.0; }\n", encoding="utf-8")
        (pathlib.Path(self.tmp.name) / "outside.glsl").write_text("// outside\n", encoding="utf-8")

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_resolves_shared_and_nested_includes(self) -> None:
        res = run_expand('#include "shared/nested.glsl"\nvoid main() {}\n', self.shared)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("nm_hash", res.stdout)
        self.assertIn("nm_nested", res.stdout)

    def test_replaces_the_include_line_with_the_header(self) -> None:
        (self.shared / "ended.glsl").write_bytes(b"float a;\n")
        (self.shared / "open.glsl").write_bytes(b"float b;")
        res = run_expand('#include "shared/ended.glsl"\n#include "shared/open.glsl"\nvoid main() {}\n', self.shared)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(res.stdout, "float a;\nfloat b;\nvoid main() {}\n")

    def test_ignores_commented_includes(self) -> None:
        src = '// #include "shared/missing.glsl"\n/*\n#include "shared/missing2.glsl"\n*/\nvoid main() {}\n'
        res = run_expand(src, self.shared)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(res.stdout, src)

    def test_rejects_traversal_and_absolute_paths(self) -> None:
        for bad in ('#include "../outside.glsl"\n', '#include "/etc/passwd"\n', '#include "shared\\\\hash.glsl"\n'):
            res = run_expand(bad, self.shared)
            self.assertNotEqual(res.returncode, 0, f"expected failure for {bad!r}")

    def test_rejects_trailing_comments_on_include_line(self) -> None:
        for bad in (
            '#include "shared/hash.glsl" // trailing\n',
            '#include "shared/hash.glsl" /* trailing */\n',
        ):
            res = run_expand(bad, self.shared)
            self.assertNotEqual(res.returncode, 0, f"expected failure for {bad!r}")

    def test_rejects_duplicate_and_cyclic_includes(self) -> None:
        dup = run_expand('#include "shared/hash.glsl"\n#include "shared/hash.glsl"\n', self.shared)
        self.assertNotEqual(dup.returncode, 0)
        self.assertIn("Duplicate shader include", dup.stderr)

        cyc = run_expand('#include "shared/cycle_a.glsl"\n', self.shared)
        self.assertNotEqual(cyc.returncode, 0)
        self.assertIn("Cyclic shader include", cyc.stderr)

    def test_rejects_version_directive_in_header(self) -> None:
        res = run_expand('#include "shared/bad_version.glsl"\n', self.shared)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("#version", res.stderr)


if __name__ == "__main__":
    unittest.main()
