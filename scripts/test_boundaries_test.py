"""Regression cases for the test-source check. Run with python3 scripts/test_boundaries_test.py."""
import contextlib
import io
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import check_test_boundaries as boundaries


class TestBoundaries(unittest.TestCase):
    def audit(self, source, inventory=""):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "instantwm").mkdir()
            (root / "docs").mkdir()
            (root / "instantwm/example_tests.blood").write_text(source)
            (root / "docs/TESTING.md").write_text(inventory)
            with patch.object(boundaries, 'ROOT', root), contextlib.redirect_stdout(io.StringIO()):
                return boundaries.check()

    def test_explicit_live_provider(self):
        source = 'test "probe" { provide {\n std.sys.Host\n } {} }'
        self.assertTrue(self.audit(source))
        self.assertFalse(self.audit('@tag("integration")\n' + source))

    def test_engine_filters_cannot_exclude_a_test_from_both_runs(self):
        self.assertTrue(self.audit('@tag("vm")\n@tag("native")\ntest "lost" {}'))

    def test_helper_cannot_hide_a_host(self):
        self.assertTrue(self.audit('extern service Display {}\nfn helper() { provide { Display } {} }'))

    def test_desktop_layers_are_forbidden_even_in_integration(self):
        for layer in ['PortalNotifications', 'ApplicationLaunch', 'SessionBus']:
            with self.subTest(layer=layer):
                self.assertTrue(self.audit('@tag("integration")\ntest "bad" { provide { '
                                           + layer + '.Desktop } {} }'))

    def test_empty_tests_are_rejected(self):
        self.assertTrue(self.audit('test "placeholder" {\n    // later\n}\n'))
        self.assertFalse(self.audit('test "checks" { assert 1u32 == 1u32 }'))

    def test_triple_quoted_fixtures_are_inert(self):
        source = ('test "fixture" {\n'
                  '    let text = """\n'
                  'test "fake" {\n'
                  '  provide { std.sys.Host }\n'
                  '  apply_effects({})\n'
                  '}\n'
                  '"""\n'
                  '    assert text.len() > 0u64\n'
                  '}\n')
        self.assertFalse(self.audit(source))

    def test_comments_and_fixtures_are_inert(self):
        self.assertFalse(self.audit('test "fake" { // provide { std.sys.Host }\n'
                                    'let input = "apply_effects({})"\nprovide { std.sys.MemFs() } {} }'))

    def test_documented_model_needs_exploration_and_reachability(self):
        declaration = 'impl verify.Model<State, Action> for Editor {}\n'
        inventory = '| `Editor` | editing | one entry |'
        proof = ('test "proof" { let spec = verify.spec<Editor, State, Action>(Editor {})\n'
                 'let space = spec.explore(.{})\n'
                 'assert space.is_exhausted() && space.states_len() == 3u64 }')
        self.assertTrue(self.audit(declaration, inventory))
        self.assertTrue(self.audit(declaration + proof))
        self.assertTrue(self.audit(declaration + proof.replace('states_len', 'missing'), inventory))
        self.assertFalse(self.audit(declaration + proof, inventory))


if __name__ == '__main__':
    unittest.main()
