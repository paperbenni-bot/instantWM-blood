"""Regression cases for scripts/check_package_layout.py."""
import contextlib
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import check_package_layout as layout


@contextlib.contextmanager
def fixture(*, prod_sources='"prod.c"', hook_body=None,
            hook_batch=None, members='"instantwm", "testclients"'):
    if hook_body is None:
        hook_body = (
            'namespace instantwm\n'
            '@c_fn("wmwl_test_bar")\n'
            'pub fn bar() -> i32 { 1i32 }\n'
        )
    if hook_batch is None:
        hook_batch = (
            '        Batch { name: "test_hooks", marks: [.Test], '
            'include: ["instantwm/*_test_hooks.blood"] }\n'
        )
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "instantwm/backend").mkdir(parents=True)
        (root / "testclients").mkdir()
        (root / "workspace.blood").write_text(
            f'Workspace {{ members: [{members}], toolchain: "0.0.30" }}\n')
        (root / "instantwm/package.blood").write_text(
            f'''Package {{
    name: "instantwm"
    entry: "instantwm.main"
    ffi: Ffi {{
        links: [
            Link {{ include_dirs: ["."] }}
            Link {{
                target: "linux"
                c_sources: [{prod_sources}]
                c_flags: ["-std=c11", "-Wall", "-Wextra"]
                libs: ["m"]
            }}
            Link {{ target: "linux-x64", c_flags: ["-I/x64"] }}
        ]
    }}
    batches: [
        Batch {{ name: "instantwm", include: ["instantwm/*.blood"], exclude: ["instantwm/*_tests.blood", "instantwm/*_test_hooks.blood"] }}
{hook_batch}        Batch {{ name: "tests", marks: [.Test, .Leaf], include: ["instantwm/*_tests.blood"] }}
    ]
}}
''')
        (root / "instantwm/prod.c").write_text("int prod(void) { return 0; }\n")
        (root / "instantwm/main.blood").write_text(
            "namespace instantwm\npub fn main() -> u8 { 0u8 }\n")
        (root / "instantwm/backend/bar.blood").write_text("namespace instantwm\n")
        (root / "instantwm/backend/bar_tests.blood").write_text(
            'namespace instantwm\ntest "layout" { assert 1u32 == 1u32 }\n')
        (root / "instantwm/backend/bar_test_hooks.blood").write_text(hook_body)
        (root / "testclients/package.blood").write_text(
            '''Package {
    name: "testclients"
    ffi: Ffi {
        links: [
            Link { include_dirs: ["."] }
            Link {
                target: "linux"
                c_sources: ["wayland_tests.c"]
                c_flags: ["-std=c11", "-Wall", "-Wextra"]
                libs: ["m"]
            }
            Link { target: "linux-x64", c_flags: ["-I/x64"] }
        ]
    }
}
''')
        (root / "testclients/wayland_tests.c").write_text(
            "int test(void) { return 1; }\n")
        yield root


def run_check(root):
    with patch.object(layout, "ROOT", root), \
            patch.object(layout, "INSTANTWM", root / "instantwm"), \
            patch.object(layout, "PKG", root / "instantwm/package.blood"), \
            patch.object(layout, "TEST_PKG", root / "testclients/package.blood"), \
            patch.object(layout, "WORKSPACE", root / "workspace.blood"):
        return layout.check()


class TestPackageLayout(unittest.TestCase):
    def test_valid_layout(self):
        with fixture() as root:
            self.assertEqual(run_check(root), [])

    def test_target_specific_flags_on_wrong_architecture_rejected(self):
        with fixture() as root:
            path = root / "testclients/package.blood"
            path.write_text(path.read_text().replace("linux-x64", "linux-arm64"))
            self.assertTrue(any("c_flags" in error for error in run_check(root)))

    def test_production_test_sources_rejected(self):
        with fixture(prod_sources='"prod.c", "wayland_tests.c"') as root:
            errors = run_check(root)
            self.assertTrue(any("c_sources" in error for error in errors))

    def test_hook_in_production_rejected(self):
        with fixture() as root:
            (root / "instantwm/backend/bar.blood").write_text(
                'namespace instantwm\n'
                '@c_fn("wmwl_test_bar")\n'
                'pub fn bar() -> i32 { 1i32 }\n'
            )
            errors = run_check(root)
            self.assertTrue(any("test-only hook" in error for error in errors))

    def test_missing_workspace_member_rejected(self):
        with fixture(members='"instantwm"') as root:
            errors = run_check(root)
            self.assertTrue(any("testclients" in error for error in errors))

    def test_c_flag_divergence_rejected(self):
        with fixture() as root:
            manifest = root / "testclients/package.blood"
            manifest.write_text(manifest.read_text().replace('"m"', '"dl"'))
            errors = run_check(root)
            self.assertTrue(any("libs" in e for e in errors))

    def test_hook_file_in_production_batch_rejected(self):
        with fixture(hook_batch="") as root:
            errors = run_check(root)
            self.assertTrue(
                any("test hook file" in error or "production file" in error
                    for error in errors))


if __name__ == "__main__":
    unittest.main()
