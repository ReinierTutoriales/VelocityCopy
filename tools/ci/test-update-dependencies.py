#!/usr/bin/env python3
"""Unit tests for tools/ci/update-dependencies.py."""

import base64
import datetime
import hashlib
import importlib.util
import io
import tempfile
import unittest
import urllib.error
import zipfile
from email.message import Message
from pathlib import Path
from unittest import mock

SPEC = importlib.util.spec_from_file_location(
    "update_dependencies",
    Path(__file__).with_name("update-dependencies.py"),
)
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


class UpdateDependenciesTests(unittest.TestCase):
    def setUp(self):
        MOD.download.cache_clear()

    def test_download_retries_429_and_caches(self):
        headers = Message()
        headers["Retry-After"] = "0"
        err = urllib.error.HTTPError("https://example.com/a", 429, "Too Many Requests", headers, None)
        response = mock.MagicMock()
        response.__enter__.return_value.read.return_value = b"payload"

        with mock.patch.object(MOD.urllib.request, "urlopen", side_effect=[err, response]) as mocked_open:
            with mock.patch.object(MOD.time, "sleep") as mocked_sleep:
                first = MOD.download("https://example.com/a")
                second = MOD.download("https://example.com/a")

        self.assertEqual(first, b"payload")
        self.assertEqual(second, b"payload")
        self.assertEqual(mocked_open.call_count, 2)
        mocked_sleep.assert_called_once_with(0)

    def test_nsis_update_verifies_makensis_and_rewrites_pins(self):
        old_hash = "a" * 64
        pkg_yml = (
            "      - name: Cache pinned NSIS\n"
            "        with:\n"
            "          path: ${{ runner.temp }}/nsis-3.13.zip\n"
            f"          key: nsis-3.13-${{{{ matrix.arch }}}}-{old_hash}\n"
            "      - name: Fetch and verify pinned NSIS\n"
            "        run: |\n"
            '          $version = "3.13"\n'
            f'          $expected = "{old_hash}"\n'
        )
        rss = (
            "<rss><channel>"
            "<item><title>/NSIS 3/3.14/nsis-3.14.zip</title><link>https://sourceforge.net/projects/nsis/files/NSIS%203/3.14/nsis-3.14.zip/download</link></item>"
            "<item><title>/NSIS 3/3.15rc1/nsis-3.15rc1.zip</title></item>"
            "</channel></rss>"
        ).encode("utf-8")

        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w") as zf:
            zf.writestr("nsis-3.14/makensis.exe", b"MZ")
        archive_bytes = buf.getvalue()
        new_hash = hashlib.sha256(archive_bytes).hexdigest()

        workflows = {".github/workflows/package.yml": pkg_yml}
        output = {}
        with mock.patch.object(MOD, "download", side_effect=[rss, archive_bytes]):
            MOD.nsis_update(workflows, output)

        updated = output[".github/workflows/package.yml"]
        self.assertIn("nsis-3.14.zip", updated)
        self.assertIn(f"nsis-3.14-${{{{ matrix.arch }}}}-{new_hash}", updated)
        self.assertIn('$version = "3.14"', updated)
        self.assertIn(f'$expected = "{new_hash}"', updated)

    def test_prepare_release_updates_version_cmake_and_changelog(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "src/ui/VelocityCopy.UI").mkdir(parents=True)
            (root / "src/ui/VelocityCopy.UI/Version.h").write_text(
                "#define VELOCITYCOPY_VERSION_MAJOR 1\n"
                "#define VELOCITYCOPY_VERSION_MINOR 5\n"
                "#define VELOCITYCOPY_VERSION_PATCH 3\n"
                "#define VELOCITYCOPY_VERSION_BUILD 0\n"
                '#define VELOCITYCOPY_VERSION_STRING "1.5.3.0"\n'
            )
            (root / "CMakeLists.txt").write_text("project(VelocityCopy VERSION 1.5.3 LANGUAGES CXX)\n")
            (root / "CHANGELOG.md").write_text("# Changelog\n\n## 1.5.3 — 2026-11-30\n\n- Old.\n")

            changes = {
                MOD.PROJECT: (
                    '<PackageReference Include="Microsoft.Web.WebView2" Version="1.0.4370.26" />',
                    '<PackageReference Include="Microsoft.Web.WebView2" Version="1.0.4400.1" />',
                )
            }
            new_version = MOD.prepare_release(changes, root=root, today=datetime.date(2026, 12, 7))

        self.assertEqual(new_version, "1.5.4")
        self.assertIn("#define VELOCITYCOPY_VERSION_PATCH 4", changes[MOD.VERSION_HEADER][1])
        self.assertIn('#define VELOCITYCOPY_VERSION_STRING "1.5.4.0"', changes[MOD.VERSION_HEADER][1])
        self.assertIn("project(VelocityCopy VERSION 1.5.4 LANGUAGES CXX)", changes[MOD.CMAKE_FILE][1])
        self.assertIn("## 1.5.4 — 2026-12-07\n\n- Update Microsoft.Web.WebView2 1.0.4400.1.", changes[MOD.CHANGELOG_FILE][1])

    def test_resume_waits_for_exact_main_push_and_dispatches_without_resolving(self):
        sha = "a" * 40
        header = b'#define VELOCITYCOPY_VERSION_STRING "1.5.4.0"\n'
        with mock.patch.object(MOD, "api", side_effect=[
            {"status": "ahead"},
            {"content": base64.b64encode(header).decode()},
            [],
            {"workflow_runs": []},
        ]), mock.patch.object(MOD, "wait_for_runs") as wait, mock.patch.object(MOD, "run") as run, \
                mock.patch.object(MOD, "resolve") as resolve:
            MOD.resume_release("1.5.4", sha)
        wait.assert_called_once_with(("ci.yml", "package.yml"), sha, "push", branch="main")
        run.assert_called_once_with("gh", "workflow", "run", "release.yml", "--repo", MOD.REPO,
                                    "--ref", "main", "-f", "version=1.5.4", "-f", f"sha={sha}")
        resolve.assert_not_called()

    def test_resume_does_not_dispatch_a_second_release_run(self):
        sha = "a" * 40
        header = base64.b64encode(b'#define VELOCITYCOPY_VERSION_STRING "1.5.4.0"\n').decode()
        running = {"display_title": f"Release 1.5.4 ({sha})", "status": "in_progress",
                   "html_url": "https://github.com/example/releases/actions/runs/1"}
        with mock.patch.object(MOD, "api", side_effect=[
            {"status": "identical"}, {"content": header}, [], {"workflow_runs": [running]},
        ]), mock.patch.object(MOD, "wait_for_runs"), mock.patch.object(MOD, "run") as run:
            MOD.resume_release("1.5.4", sha)
        run.assert_not_called()

    def test_resume_rejects_a_commit_outside_main(self):
        with mock.patch.object(MOD, "api", return_value={"status": "diverged"}), \
                mock.patch.object(MOD, "run") as run:
            with self.assertRaisesRegex(ValueError, "not on main"):
                MOD.resume_release("1.5.4", "a" * 40)
        run.assert_not_called()


if __name__ == "__main__":
    unittest.main()
