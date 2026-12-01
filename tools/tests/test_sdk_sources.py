"""Pinned SDK sources and managed tools: lazy installs, checkout revisions, tool paths."""

from __future__ import annotations

import dataclasses
import hashlib
import io
import os
import shlex
import subprocess
import tarfile
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from newmota import host
from newmota.catalog import resolve_environment
from newmota.model import SetupUnavailable
from newmota.platforms.amebad import device as amebad_device
from newmota.platforms.beken import device as beken_device
from newmota.platforms.pico import device as pico_device
from newmota.platforms.pico import images as pico_images

ARCHIVE_URL = "https://example.invalid/test-sdk-1.0.tar.xz"


def sdk_archive() -> bytes:
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w:xz") as bundle:
        content = b"int sdk;\n"
        member = tarfile.TarInfo("test-sdk/source.c")
        member.size = len(content)
        bundle.addfile(member, io.BytesIO(content))
    return data.getvalue()


class SdkArchiveInstallTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve() / "cache dir"
        # Extracted trees are read-only; this cleanup runs before the directory's.
        self.addCleanup(lambda: self.root.exists() and host.make_owner_writable(self.root))
        environment = {"NEWMOTA_SDK_PATH": str(self.root / "sdk"), "NEWMOTA_SDK_MODE": "archive"}
        patcher = mock.patch.dict(os.environ, environment)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.data = sdk_archive()
        self.sdk = dataclasses.replace(
            host.load_sdk_version("beken"),
            archive=ARCHIVE_URL,
            archive_sha256=hashlib.sha256(self.data).hexdigest(),
        )
        self.destination = self.sdk.archive_dir
        self.downloads = self.root / "downloads"

    def serve(self):
        return mock.patch.object(host.urllib.request, "urlopen", lambda url: io.BytesIO(self.data))

    def install(self, sdk=None):
        with redirect_stderr(io.StringIO()):
            return host.install_sdk_archive(sdk or self.sdk, dry_run=False)

    def test_progress_goes_to_stderr_only(self):
        stdout, stderr = io.StringIO(), io.StringIO()
        with self.serve(), redirect_stdout(stdout), redirect_stderr(stderr):
            destination = host.install_sdk_archive(self.sdk, dry_run=False)
        self.assertEqual(stdout.getvalue(), "")
        self.assertIn(f"Downloading {ARCHIVE_URL}", stderr.getvalue())
        self.assertEqual(destination, self.destination)
        self.assertTrue((destination / "source.c").is_file())
        self.assertTrue((destination / host.SDK_ARCHIVE_STAMP).is_file())
        self.assertEqual([path.name for path in self.downloads.iterdir()], ["test-sdk-1.0.tar.xz"])

    def test_failed_download_leaves_no_partial_file(self):
        def failing(error):
            def download(url, destination):
                destination.write_bytes(b"partial")
                raise error

            return download

        for error in (OSError("connection reset"), KeyboardInterrupt()):
            with (
                self.subTest(error=type(error).__name__),
                mock.patch.object(host, "_download", failing(error)),
                self.assertRaises(type(error)),
            ):
                self.install()
            self.assertEqual(list(self.downloads.iterdir()), [])
            self.assertFalse(self.destination.exists())

    def test_checksum_mismatch_leaves_no_partial_file(self):
        sdk = dataclasses.replace(self.sdk, archive_sha256="0" * 64)
        with self.serve(), self.assertRaisesRegex(SetupUnavailable, "checksum mismatch"):
            self.install(sdk)
        self.assertEqual(list(self.downloads.iterdir()), [])

    def test_tree_renamed_in_by_a_parallel_install_is_accepted(self):
        original = Path.exists

        def exists(path, *arguments, **options):
            if path == self.destination and not original(path):
                # A parallel process renames its finished, stamped tree in right now.
                self.destination.mkdir(parents=True)
                (self.destination / host.SDK_ARCHIVE_STAMP).write_text("{}\n", encoding="utf-8")
            return original(path, *arguments, **options)

        with (
            mock.patch.object(Path, "exists", exists),
            mock.patch.object(host, "_download", mock.Mock(side_effect=AssertionError)),
        ):
            self.assertEqual(self.install(), self.destination)

    def test_incomplete_directory_message_is_shell_quoted(self):
        self.destination.mkdir(parents=True)
        with self.assertRaises(SetupUnavailable) as raised:
            self.install()
        quoted = shlex.quote(str(self.destination))
        self.assertNotEqual(quoted, str(self.destination))
        self.assertIn(f"chmod -R u+w {quoted} && rm -rf {quoted}", str(raised.exception))


class SdkCheckoutRevisionTest(unittest.TestCase):
    def setUp(self):
        # Resolved before the forced checkout mode: the catalog reads the ESP-IDF sources.
        self.beken = resolve_environment("cb2s-2m")
        self.amebad = resolve_environment("bw16-2m")
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        for patcher in (
            mock.patch.object(host, "SDK_SOURCE_DIR", Path(temporary.name).resolve()),
            mock.patch.dict(os.environ, {"NEWMOTA_SDK_MODE": "checkout"}),
        ):
            patcher.start()
            self.addCleanup(patcher.stop)

    @staticmethod
    def checkout(key: str) -> str:
        """A one-commit .sdk/ checkout that is never at the real pin."""

        path = host.load_sdk_version(key).checkout
        path.mkdir(parents=True)
        identity = ["-c", "user.name=Newmota", "-c", "user.email=newmota@example.invalid"]
        for command in (["init", "-q"], [*identity, "commit", "-q", "--allow-empty", "-m", "x"]):
            subprocess.run(["git", "-C", str(path), *command], check=True, capture_output=True)
        return subprocess.run(
            ["git", "-C", str(path), "rev-parse", "HEAD"],
            check=True,
            capture_output=True,
            text=True,
        ).stdout.strip()

    def test_checkout_at_the_pinned_revision_is_read(self):
        revision = self.checkout("beken")
        sdk = dataclasses.replace(host.load_sdk_version("beken"), revision=revision)
        self.assertEqual(host.ensure_sdk_files(sdk), sdk.checkout)
        # Verified once per process: catalog loads read SDK files thousands of times.
        with mock.patch.object(host, "checked_out_revision", side_effect=AssertionError):
            self.assertEqual(host.ensure_sdk_files(sdk), sdk.checkout)

    def test_checkout_at_another_revision_is_refused(self):
        self.checkout("beken")
        with self.assertRaisesRegex(host.SdkVersionError, "revision mismatch"):
            host.ensure_sdk_files(host.load_sdk_version("beken"))

    def test_missing_checkout_is_refused(self):
        with self.assertRaisesRegex(SetupUnavailable, "make sdk-checkout SDK=beken"):
            host.ensure_sdk_files(host.load_sdk_version("beken"))

    def test_flashing_refuses_a_checkout_at_another_revision(self):
        self.checkout("beken")
        with self.assertRaisesRegex(host.SdkVersionError, "revision mismatch"):
            beken_device._layout_for(self.beken)

        self.checkout("amebad")
        uploads = []
        factory = SimpleNamespace(steps=lambda *_: None)
        with (
            mock.patch.object(amebad_device, "upload", lambda *arguments, **_: uploads.append(1)),
            self.assertRaisesRegex(host.SdkVersionError, "revision mismatch"),
        ):
            amebad_device.AmebadFlasher().flash_factory(self.amebad, factory, "/dev/null", None)
        self.assertEqual(uploads, [])


class PicotoolTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.tools = Path(temporary.name).resolve()
        patcher = mock.patch.dict(os.environ, {"NEWMOTA_TOOLS_PATH": str(self.tools)})
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_windows_executable_is_where_the_release_archive_puts_it(self):
        version = pico_device.PROGRAMMER_VERSION
        expected = self.tools / "pico-sdk" / f"picotool-{version}" / "picotool" / "picotool.exe"
        expected.parent.mkdir(parents=True)
        expected.write_bytes(b"")
        context = SimpleNamespace(sdk=host.load_sdk_version("pico-sdk"))
        with mock.patch.object(pico_images, "os", SimpleNamespace(name="nt")):
            self.assertEqual(pico_images.picotool_executable(version), expected)
            self.assertEqual(pico_device._programmer(), [str(expected)])
            self.assertEqual(pico_images._pico_picotool(context), expected)

    def test_programmer_is_installed_before_the_bootsel_countdown(self):
        events = []
        clock = SimpleNamespace(monotonic=lambda: events.append("countdown") or 0.0, sleep=None)
        with (
            mock.patch.object(
                pico_device, "_programmer", lambda: events.append("programmer") or []
            ),
            mock.patch.object(pico_device, "time", clock),
            mock.patch.object(pico_device, "notice", lambda *_: None),
            mock.patch.object(pico_device.PicoFlasher, "_run_picotool", lambda *_: "info"),
        ):
            self.assertEqual(pico_device.PicoFlasher()._enter_bootsel(), "info")
        self.assertEqual(events, ["programmer", "countdown"])


if __name__ == "__main__":
    unittest.main()
