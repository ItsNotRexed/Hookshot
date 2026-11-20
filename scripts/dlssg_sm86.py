"""dlssg_for_sm86 for a Windows game folder: the third-party enabler that lets NVIDIA DLSS Frame Generation run on RTX 20 and
30 cards through NGX's D3D12 side (gpu/vk/vk_dlssg_d3d12.cpp, RX_VK_DLSS_FG_D3D12).

It is not Hookshot's and not NVIDIA's: https://github.com/sdli1995/dlssg_for_sm86. Its own code is under the MIT license,
but its release package also carries NVIDIA's DLSS Frame Generation runtime (nvngx_dlssg.dll) and kernel packs made from
NVIDIA's kernels, in binary form and under no license of the project's (its THIRD_PARTY_NOTICES.txt). Hookshot never
includes or redistributes it: this downloads the project's newest release (or --tag's) from GitHub, checks the zip
against the SHA-256 GitHub gives for it, and puts in <game folder>:
  - winmm.dll, the package's proxy for an exe that loads winmm (alternatives/winmm.dll; hookshot.exe does);
  - dlssg_sm86.ini, its settings, only when the folder has none (the player's settings stay); the D3D12 route turns on
    by itself where this file is and NGX's Vulkan side refuses DLSS-G;
  - dlssg_sm86/backend, kernels and runtime, the files frame generation loads, with the project's LICENSE.md and
    THIRD_PARTY_NOTICES.txt beside them, and hookshot_release.txt (which release, its SHA-256).
Not the package's super resolution (dlssg_sm86/sr) or XeSS (dlssg_sm86/xefg) files: Hookshot uses neither.

Usage:  python -I scripts/dlssg_sm86.py [--accept-notice] [--tag <tag>] [--cache <folder>] [--remove] <game folder>
  --accept-notice: the notice below accepted without the question (the Hookshot Builder's tick, scripts)
  --tag: that release, not the newest
  --cache: where the zip is kept between runs (default work/dlssg-sm86)
  --remove: what this put in the game folder taken out again (only a folder this installed: hookshot_release.txt)
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import sys
import urllib.request
import zipfile

REPO = "sdli1995/dlssg_for_sm86"
API = "https://api.github.com/repos/" + REPO + "/releases/"
ASSET = re.compile(r"^dlssg-release-[0-9A-Za-z._-]+-x64\.zip$")
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TIMEOUT = 60   # (seconds without an answer, or between two reads, before a download gives up)

INI = "dlssg_sm86.ini"
TREE = "dlssg_sm86"
MARK = TREE + "/hookshot_release.txt"
# (member of the zip, where it goes in the game folder): what is always taken
FILES = [("alternatives/winmm.dll", "winmm.dll"),
         ("LICENSE.md", TREE + "/LICENSE.md"),
         ("THIRD_PARTY_NOTICES.txt", TREE + "/THIRD_PARTY_NOTICES.txt")]
FOLDERS = [TREE + "/backend/", TREE + "/kernels/", TREE + "/runtime/"]   # (every file under each, as it is)
NEEDED = ["winmm.dll", TREE + "/backend/sm86_backend.dll", TREE + "/kernels/fg_kernels.dll", TREE + "/runtime/nvngx_dlssg.dll"]

NOTICE = """\
DLSS Frame Generation on RTX 20 and 30: this downloads dlssg_for_sm86 from github.com/%s, a project that is
neither Hookshot's nor NVIDIA's. Its release carries NVIDIA's DLSS Frame Generation runtime and kernels made from
NVIDIA's, in binary form and under no license of the project's (see its THIRD_PARTY_NOTICES.txt, put beside the files).
Hookshot never includes or redistributes it: it stays on this PC, in the game folder. Never share a game folder with
it.""" % REPO


def windows_target():
    """A game folder here is a Windows one: on Windows, or with RX_TARGET=windows (a cross build)"""
    return os.name == "nt" or os.environ.get("RX_TARGET", "").lower() == "windows"


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def release(tag=None, opener=urllib.request.urlopen):
    """(tag, asset name, its download link, its SHA-256) of the newest release, or of tag. GitHub gives the asset's digest;
    a release without one, or without one x64 zip, is not used (ValueError)"""
    url = API + ("tags/" + tag if tag else "latest")
    req = urllib.request.Request(url, headers={"Accept": "application/vnd.github+json", "User-Agent": "hookshot-dlssg-sm86"})
    with opener(req, timeout=TIMEOUT) as r:
        info = json.loads(r.read().decode("utf-8"))
    assets = [a for a in info.get("assets", []) if ASSET.match(str(a.get("name", "")))]
    if len(assets) != 1:
        raise ValueError("dlssg-sm86: release %s has %d x64 packages, not one: not used" % (info.get("tag_name"), len(assets)))
    a = assets[0]
    digest = str(a.get("digest") or "")
    if not re.match(r"^sha256:[0-9a-f]{64}$", digest):
        raise ValueError("dlssg-sm86: GitHub gives no SHA-256 for %s: not used" % a["name"])
    link = str(a.get("browser_download_url", ""))
    if not link.startswith("https://github.com/%s/releases/download/" % REPO):
        raise ValueError("dlssg-sm86: %s is not a download of %s's releases: not used" % (link, REPO))
    return str(info["tag_name"]), a["name"], link, digest[len("sha256:"):]


def download(link, name, digest, cache, opener=urllib.request.urlopen):
    """The zip into cache, unless it is there already with that SHA-256 (to .part, moved in only when its SHA-256 is the
    one expected; otherwise deleted, and ValueError). Returns its path"""
    dst = os.path.join(cache, name)
    if os.path.isfile(dst) and sha256(dst) == digest:
        return dst
    os.makedirs(cache, exist_ok=True)
    tmp = dst + ".part"
    try:
        req = urllib.request.Request(link, headers={"User-Agent": "hookshot-dlssg-sm86"})
        with opener(req, timeout=TIMEOUT) as r, open(tmp, "wb") as f:
            shutil.copyfileobj(r, f, 1 << 20)
        if sha256(tmp) != digest:
            raise ValueError("dlssg-sm86: %s is not the file GitHub describes (SHA-256): not used" % name)
        os.replace(tmp, dst)
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)
    return dst


def plan(names):
    """[(member, its place in the game folder)] for the zip's member names: FILES and every file under FOLDERS. A name with
    a backslash, a drive, a leading / or a .. part is never taken"""
    def safe(n):
        return "\\" not in n and ":" not in n and not n.startswith("/") and ".." not in n.split("/")
    names = [n for n in names if safe(n) and not n.endswith("/")]
    out = [(m, dst) for m, dst in FILES if m in names]
    out += [(n, n) for n in names if any(n.startswith(f) for f in FOLDERS)]
    return out


def install(zip_path, game, tag, digest):
    """The package's files into the game folder (dlssg_sm86.ini only when there is none). Returns the places written"""
    placed = []
    with zipfile.ZipFile(zip_path) as z:
        names = z.namelist()
        todo = plan(names)
        missing = [n for n in NEEDED if n not in {dst for _, dst in todo}]
        if missing:
            raise ValueError("dlssg-sm86: release %s has no %s: not installed" % (tag, ", ".join(missing)))
        if INI in names and not os.path.isfile(os.path.join(game, INI)):
            todo.append((INI, INI))
        for member, rel in todo:
            dst = os.path.join(game, *rel.split("/"))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with z.open(member) as src, open(dst + ".part", "wb") as f:
                shutil.copyfileobj(src, f, 1 << 20)
            os.replace(dst + ".part", dst)
            placed.append(rel)
    with open(os.path.join(game, *MARK.split("/")), "w", encoding="utf-8", newline="\n") as f:
        f.write("%s\n%s\n" % (tag, digest))
    return placed


def installed(game):
    """The release installed in this game folder by this script (hookshot_release.txt's tag), or None"""
    try:
        with open(os.path.join(game, *MARK.split("/")), encoding="utf-8") as f:
            return f.readline().strip() or None
    except OSError:
        return None


def remove(game):
    """What install() put in the game folder taken out, the player's dlssg_sm86.ini included (without the proxy, the route
    it turns on has nothing to talk to). Only a folder with hookshot_release.txt; returns whether one was removed"""
    if installed(game) is None:
        return False
    for rel in ("winmm.dll", INI):
        p = os.path.join(game, rel)
        if os.path.isfile(p):
            os.remove(p)
    shutil.rmtree(os.path.join(game, TREE), ignore_errors=True)
    return True


def accepted(flag, ask=input, interactive=None):
    """The notice, accepted: the flag, or a typed yes when there is someone to ask"""
    if flag:
        return True
    if not (sys.stdin.isatty() if interactive is None else interactive):
        return False
    try:
        return ask("Download it? Type yes to go on: ").strip().lower() in ("y", "yes")
    except EOFError:
        return False


def fetch_into(game, cache, tag=None, say=print, opener=urllib.request.urlopen):
    """The newest release (or tag) into the game folder; returns its tag"""
    tag, name, link, digest = release(tag, opener)
    zip_path = download(link, name, digest, cache, opener)
    install(zip_path, game, tag, digest)
    say("dlssg-sm86: release %s in %s (winmm.dll, %s, %s\\)" % (tag, game, INI, TREE))
    return tag


def main(argv=None):
    p = argparse.ArgumentParser(description=(__doc__ or "").split("\n")[0])
    p.add_argument("game")
    p.add_argument("--accept-notice", action="store_true")
    p.add_argument("--tag")
    p.add_argument("--cache", default=os.path.join(ROOT, "work", "dlssg-sm86"))
    p.add_argument("--remove", action="store_true")
    a = p.parse_args(argv)
    if a.remove:
        print("dlssg-sm86: %s" % ("taken out of " + a.game if remove(a.game) else "not installed by Hookshot in " + a.game))
        return 0
    if not windows_target():
        print("dlssg-sm86: Windows only (NGX's D3D12 side): nothing downloaded", file=sys.stderr)
        return 2
    print(NOTICE, flush=True)
    if not accepted(a.accept_notice):
        print("dlssg-sm86: not accepted (--accept-notice, or yes when asked): nothing downloaded", file=sys.stderr, flush=True)
        return 2
    try:
        fetch_into(a.game, a.cache, a.tag)
    except (OSError, ValueError, KeyError, zipfile.BadZipFile) as e:
        print("dlssg-sm86: %s" % e, file=sys.stderr, flush=True)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
