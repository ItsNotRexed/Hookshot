"""scripts/dlssg_sm86.py: the release lookup, the SHA-256 check, what it takes out of the package and where it puts it,
the player's settings kept, and its removal, without the network.

Run with: python -I tests/test_dlssg_sm86.py
"""
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
from types import SimpleNamespace
import tempfile
import unittest
from unittest import mock
import zipfile


ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("dlssg_sm86_under_test", ROOT / "scripts" / "dlssg_sm86.py")
sm86 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sm86)

LINK = "https://github.com/sdli1995/dlssg_for_sm86/releases/download/0.4.2/dlssg-release-0.4.2-x64.zip"


def package(extra=(), leave_out=()):
    """A release zip's bytes shaped as 0.4.2's"""
    members = {
        "version.dll": b"proxy v", "alternatives/winmm.dll": b"proxy winmm", "alternatives/dxgi.dll": b"proxy dxgi",
        "dlssg_sm86.ini": b"[General]\nEnabled=1\n", "README.md": b"readme", "LICENSE.md": b"MIT",
        "THIRD_PARTY_NOTICES.txt": b"notices", "dlssg_sm86/backend/sm86_backend.dll": b"backend",
        "dlssg_sm86/kernels/fg_kernels.dll": b"kernels", "dlssg_sm86/runtime/nvngx_dlssg.dll": b"dlssg",
        "dlssg_sm86/sr/nvngx_dlss.dll": b"sr", "dlssg_sm86/xefg/xefg_kernels.dll": b"xefg",
    }
    members.update(dict(extra))
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as z:
        for n, data in members.items():
            if n not in leave_out:
                z.writestr(n, data)
    return buf.getvalue()


def release_json(data, name="dlssg-release-0.4.2-x64.zip", digest=None, link=LINK, more=()):
    assets = [{"name": name, "browser_download_url": link,
               "digest": digest if digest is not None else "sha256:" + hashlib.sha256(data).hexdigest()}]
    return json.dumps({"tag_name": "0.4.2", "assets": assets + list(more)}).encode()


class Opener:
    """urlopen over url -> bytes; records what was asked for"""
    def __init__(self, contents):
        self.contents, self.asked = contents, []

    def __call__(self, req, timeout=None):
        if timeout != sm86.TIMEOUT:
            raise AssertionError("urlopen without the timeout (%r)" % (timeout,))
        url = req.full_url
        self.asked.append(url)
        return io.BytesIO(self.contents[url])


class ReleaseTests(unittest.TestCase):
    def test_latest_and_tag(self):
        data = package()
        o = Opener({sm86.API + "latest": release_json(data), sm86.API + "tags/0.4.1": release_json(data)})
        tag, name, link, digest = sm86.release(None, o)
        self.assertEqual((tag, name, link), ("0.4.2", "dlssg-release-0.4.2-x64.zip", LINK))
        self.assertEqual(digest, hashlib.sha256(data).hexdigest())
        sm86.release("0.4.1", o)
        self.assertEqual(o.asked, [sm86.API + "latest", sm86.API + "tags/0.4.1"])

    def test_no_digest_is_refused(self):
        o = Opener({sm86.API + "latest": release_json(package(), digest="")})
        with self.assertRaisesRegex(ValueError, "no SHA-256"):
            sm86.release(None, o)

    def test_a_link_elsewhere_is_refused(self):
        o = Opener({sm86.API + "latest": release_json(package(), link="https://example.com/dlssg-release-0.4.2-x64.zip")})
        with self.assertRaisesRegex(ValueError, "not a download"):
            sm86.release(None, o)

    def test_two_packages_are_refused(self):
        other = {"name": "dlssg-release-0.4.2b-x64.zip", "browser_download_url": LINK, "digest": "sha256:" + "0" * 64}
        o = Opener({sm86.API + "latest": release_json(package(), more=[other])})
        with self.assertRaisesRegex(ValueError, "2 x64 packages"):
            sm86.release(None, o)


class InstallTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.game = os.path.join(self.tmp.name, "game")
        self.cache = os.path.join(self.tmp.name, "cache")
        os.makedirs(self.game)

    def tearDown(self):
        self.tmp.cleanup()

    def fetch(self, data, digest=None):
        o = Opener({sm86.API + "latest": release_json(data, digest=digest), LINK: data})
        return sm86.fetch_into(self.game, self.cache, say=lambda _: None, opener=o), o

    def files(self):
        out = set()
        for d, _, fs in os.walk(self.game):
            out |= {os.path.relpath(os.path.join(d, f), self.game).replace(os.sep, "/") for f in fs}
        return out

    def test_what_goes_where(self):
        tag, _ = self.fetch(package())
        self.assertEqual(tag, "0.4.2")
        self.assertEqual(self.files(), {
            "winmm.dll", "dlssg_sm86.ini", "dlssg_sm86/LICENSE.md", "dlssg_sm86/THIRD_PARTY_NOTICES.txt",
            "dlssg_sm86/backend/sm86_backend.dll", "dlssg_sm86/kernels/fg_kernels.dll",
            "dlssg_sm86/runtime/nvngx_dlssg.dll", "dlssg_sm86/hookshot_release.txt"})
        self.assertEqual(Path(self.game, "winmm.dll").read_bytes(), b"proxy winmm")
        self.assertEqual(sm86.installed(self.game), "0.4.2")

    def test_wrong_sha256_installs_nothing(self):
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            self.fetch(package(), digest="sha256:" + "1" * 64)
        self.assertEqual(self.files(), set())
        self.assertEqual(os.listdir(self.cache), [])   # (no .part left)

    def test_the_players_settings_stay(self):
        Path(self.game, "dlssg_sm86.ini").write_bytes(b"[DLSSG]\nPreset=C\n")
        self.fetch(package())
        self.assertEqual(Path(self.game, "dlssg_sm86.ini").read_bytes(), b"[DLSSG]\nPreset=C\n")

    def test_a_cached_zip_is_not_downloaded_again(self):
        data = package()
        self.fetch(data)
        _, o = self.fetch(data)
        self.assertEqual(o.asked, [sm86.API + "latest"])

    def test_names_outside_the_game_folder_are_never_taken(self):
        evil = [("dlssg_sm86/runtime/../../../evil.dll", b"x"), ("dlssg_sm86/backend/..\\..\\evil2.dll", b"x"),
                ("dlssg_sm86/kernels/C:/evil3.dll", b"x")]
        self.fetch(package(extra=evil))
        self.assertFalse(any("evil" in f for f in self.files()))
        self.assertFalse(any("evil" in f for f in os.listdir(self.tmp.name)))

    def test_a_package_without_the_proxy_is_not_installed(self):
        with self.assertRaisesRegex(ValueError, "winmm.dll"):
            self.fetch(package(leave_out={"alternatives/winmm.dll"}))
        self.assertEqual(self.files(), set())

    def test_remove_only_what_it_installed(self):
        Path(self.game, "winmm.dll").write_bytes(b"someone else's")
        self.assertFalse(sm86.remove(self.game))
        self.assertTrue(Path(self.game, "winmm.dll").exists())
        self.fetch(package())
        Path(self.game, "hookshot_options.ini").write_bytes(b"keep")
        self.assertTrue(sm86.remove(self.game))
        self.assertEqual(self.files(), {"hookshot_options.ini"})
        self.assertIsNone(sm86.installed(self.game))


class NoticeTests(unittest.TestCase):
    def test_nothing_without_acceptance(self):
        self.assertFalse(sm86.accepted(False, interactive=False))
        self.assertFalse(sm86.accepted(False, ask=lambda _: "no", interactive=True))
        self.assertTrue(sm86.accepted(False, ask=lambda _: "yes", interactive=True))
        self.assertTrue(sm86.accepted(True, interactive=False))

    def test_the_notice_names_the_project_and_nvidias_files(self):
        self.assertIn("github.com/sdli1995/dlssg_for_sm86", sm86.NOTICE)
        self.assertIn("NVIDIA's DLSS Frame Generation runtime", sm86.NOTICE)
        self.assertIn("Never share a game folder", sm86.NOTICE)


def load_make_game():
    spec = importlib.util.spec_from_file_location("make_game_sm86_under_test", ROOT / "nx2" / "make_game.py")
    make_game = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(make_game)
    return make_game


class MakeGameTests(unittest.TestCase):
    """nx2/make_game.py: --fetch-dlssg-sm86 downloads before the build and installs after it, only with its notice
    accepted and with NVIDIA DLSS built in; --update keeps a folder that has it current; --no-dlssg-sm86 takes it out"""
    def setUp(self):
        self.make_game = load_make_game()
        self.tmp = tempfile.TemporaryDirectory()
        self.game = os.path.join(self.tmp.name, "game")
        os.makedirs(self.game)
        self.quiet = mock.patch("sys.stdout", io.StringIO())
        self.quiet.start()

    def tearDown(self):
        self.quiet.stop()
        self.tmp.cleanup()

    def args(self, **kw):
        base = dict(update=None, fetch_dlssg_sm86=False, accept_dlssg_sm86_notice=False, no_dlssg_sm86=False)
        base.update(kw)
        return SimpleNamespace(**base)

    def test_flags(self):
        source = (ROOT / "nx2" / "make_game.py").read_text(encoding="utf-8")
        for flag in ("--fetch-dlssg-sm86", "--accept-dlssg-sm86-notice", "--no-dlssg-sm86"):
            self.assertIn('p.add_argument("%s", action="store_true"' % flag, source)
        self.assertIn("sm86_got = fetch_sm86(a, out) if sm86_wanted(a, out) else None", source)
        self.assertIn("place_sm86(a, out, sm86_got)", source)

    def test_wanted(self):
        mg = self.make_game
        with mock.patch.object(mg, "sm86_script", return_value=sm86), mock.patch.object(mg, "LINUX", False):
            self.assertFalse(mg.sm86_wanted(self.args(), self.game))
            self.assertTrue(mg.sm86_wanted(self.args(fetch_dlssg_sm86=True), self.game))
            self.assertFalse(mg.sm86_wanted(self.args(update=self.game), self.game))   # (an update of a folder without it)
            Path(self.game, *sm86.MARK.split("/")).parent.mkdir(parents=True)
            Path(self.game, *sm86.MARK.split("/")).write_text("0.4.2\n" + "0" * 64 + "\n")
            self.assertTrue(mg.sm86_wanted(self.args(update=self.game), self.game))
            self.assertFalse(mg.sm86_wanted(self.args(update=self.game, no_dlssg_sm86=True), self.game))
        with mock.patch.object(mg, "LINUX", True):
            self.assertFalse(mg.sm86_wanted(self.args(fetch_dlssg_sm86=True), self.game))

    def test_nothing_without_the_notice(self):
        mg, fake = self.make_game, mock.Mock(installed=mock.Mock(return_value=None))
        with mock.patch.object(mg, "sm86_script", return_value=fake), mock.patch.object(mg, "say") as said, \
                self.assertRaises(SystemExit):
            mg.fetch_sm86(self.args(fetch_dlssg_sm86=True), self.game)
        fake.release.assert_not_called()
        self.assertIn("--accept-dlssg-sm86-notice", str(said.call_args))

    def test_a_failed_download_stops_the_build(self):
        mg, fake = self.make_game, mock.Mock(NOTICE="notice", release=mock.Mock(side_effect=OSError("offline")))
        with mock.patch.object(mg, "sm86_script", return_value=fake), mock.patch.object(mg, "say") as said, \
                self.assertRaises(SystemExit):
            mg.fetch_sm86(self.args(fetch_dlssg_sm86=True, accept_dlssg_sm86_notice=True), self.game)
        self.assertIn("offline", str(said.call_args))

    def test_fetch_then_place(self):
        mg, data = self.make_game, package()
        opener = Opener({sm86.API + "latest": release_json(data), LINK: data})
        cache = os.path.join(self.tmp.name, "cache")
        real_release, real_download = sm86.release, sm86.download
        # (make_game asks with the network's urlopen and work/dlssg-sm86: here the fake opener and a temporary cache)
        with mock.patch.object(mg, "sm86_script", return_value=sm86), \
                mock.patch.object(sm86, "release", lambda tag=None: real_release(tag, opener)), \
                mock.patch.object(sm86, "download", lambda link, name, digest, _cache: real_download(
                    link, name, digest, cache, opener)):
            got = mg.fetch_sm86(self.args(fetch_dlssg_sm86=True, accept_dlssg_sm86_notice=True), self.game)
            self.assertEqual(got[0], "0.4.2")
            with mock.patch.object(mg, "ngx_built", return_value=False):
                mg.place_sm86(self.args(fetch_dlssg_sm86=True), self.game, got)
            self.assertEqual(os.listdir(self.game), [])   # (no DLSS in the build: nothing put in)
            with mock.patch.object(mg, "ngx_built", return_value=True):
                mg.place_sm86(self.args(fetch_dlssg_sm86=True), self.game, got)
            self.assertEqual(sm86.installed(self.game), "0.4.2")
            self.assertTrue(os.path.isfile(os.path.join(self.game, "winmm.dll")))
            mg.place_sm86(self.args(update=self.game, no_dlssg_sm86=True), self.game, None)
            self.assertEqual(os.listdir(self.game), [])

    def test_recomplauncher_tick(self):
        # (RecompLauncher's tick: off unless ticked, Windows and NVIDIA only, its notice shown, both flags)
        manifest = json.loads((ROOT / "recomplauncher.json").read_text(encoding="utf-8"))
        option = {o["id"]: o for o in manifest["prepare"]["options"]}["dlssg_sm86"]
        self.assertEqual(option["args"], ["--fetch-dlssg-sm86", "--accept-dlssg-sm86-notice"])
        self.assertEqual(option["os"], ["windows"])
        self.assertEqual(option["gpu"], "nvidia")
        self.assertEqual(option["license"]["url"], "https://github.com/" + sm86.REPO)
        self.assertNotIn("default", option)


if __name__ == "__main__":
    unittest.main()
