"""Keep the wrapper's YACP identity when upstream env names overlap."""
import contextlib
import io
from pathlib import Path
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[1]


class GitVersionTests(unittest.TestCase):
    def test_yacp_profiles_keep_the_reserved_identity(self):
        class YacpEnv(dict):
            def AddBuildMiddleware(self, callback):
                raise AssertionError('The upstream Git suffix must not override a reserved YACP version')
        for profile in ('tiny', 'x4pro', 'x4c'):
            for flags in (['-DYACP_FIRMWARE=1'], '-DYACP_FIRMWARE=1 -DFREEINK_DEVICE_X4PRO=1'):
                with self.subTest(profile=profile, flags=flags):
                    runpy.run_path(str(ROOT / 'scripts/git_branch.py'), init_globals={
                        'Import': lambda *args: None,
                        'env': YacpEnv(PIOENV=profile, BUILD_FLAGS=flags, PROJECT_DIR=str(ROOT)),
                    })

    def test_upstream_development_profile_keeps_its_git_suffix(self):
        class UpstreamEnv(dict):
            middleware = None
            def AddBuildMiddleware(self, callback):
                self.middleware = callback
        env = UpstreamEnv(PIOENV='x4pro', BUILD_FLAGS=[], PROJECT_DIR=str(ROOT))
        with contextlib.redirect_stdout(io.StringIO()):
            runpy.run_path(str(ROOT / 'scripts/git_branch.py'), init_globals={
                'Import': lambda *args: None, 'env': env,
            })
        self.assertTrue(callable(env.middleware))


if __name__ == '__main__':
    unittest.main()
