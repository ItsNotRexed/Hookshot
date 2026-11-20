"""The merge of mods' shared files (host/mod_merge.c): the GameData list and the message archives, on files made here.

host/mod_merge.c is compiled with the host's flags beside a harness, and given files this test writes with writers of its
own (the formats' rules as the game's tools write them, kept apart from the C on purpose):

- BYML v7: a file with every value type, both byte orders, shared containers and repeated 64-bit values, read and
  written back gives the same bytes; so do an empty root and a file without strings;
- the GameData list: a base and two mods, merged entry by entry on Hash: added entries, a changed one, the later mod
  winning over the earlier (for a changed and an added entry), an array kept sorted by Hash where the game's is, another
  added to at its end, entries a mod lacks kept, a type only a mod has, MetaData from the last mod that changes it;
- SARC: read and written back gives the same bytes (alignment 8 and 4);
- MSBT: read and written back gives the same bytes (with attributes too); the labels merged: a new label, a changed one,
  the later mod winning, labels no mod changes kept, each label in its hash bucket;
- a message archive: a changed and a new inner file that is not an MSBT taken whole, a new MSBT added; the PC wording
  (texts/) as the base: a label reworded there that a mod leaves as the game's keeps the PC wording;
- the file level: the result written under the cache folder and reused at the next start while the inputs are the same,
  the winner's file served when a file does not parse (and when the merge equals it), HOS_MOD_MERGE=0.

No game files: every file here is made up.

python -I -B tests/test_mod_merge.py [--cc gcc] [--cc-arg --target=...]
"""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

RUN_ALL_ARGS = ["--cc", "gcc"]

ROOT = Path(__file__).resolve().parents[1]


def check(ok, what):
    if not ok:
        raise SystemExit("FAIL: " + what)


def align(n, a):
    return (n + a - 1) // a * a


# ---- BYML v7. Values: (tag, payload): str, bin, arr [..], dict {key: v}, h32 / h64 {int: v}, bool, int, f32 (bits), u32,
# i64, u64, f64 (bits), null
TYPES = {"str": 0xA0, "bin": 0xA1, "arr": 0xC0, "dict": 0xC1, "h32": 0x20, "h64": 0x21, "bool": 0xD0, "int": 0xD1,
         "f32": 0xD2, "u32": 0xD3, "i64": 0xD4, "u64": 0xD5, "f64": 0xD6, "null": 0xFF}
CONTAINERS = ("arr", "dict", "h32", "h64")
WIDE = ("bin", "i64", "u64", "f64")


def S(s): return ("str", s)
def I(i): return ("int", i)
def U(i): return ("u32", i)
def D(**kw): return ("dict", kw)
def A(*v): return ("arr", list(v))


def children(v):
    t, p = v
    if t == "arr":
        return list(p)
    if t == "dict":
        return [p[k] for k in sorted(p, key=lambda k: k.encode())]
    return [p[k] for k in sorted(p)]


def canon(v):
    t, p = v
    if t == "arr":
        return (t, tuple(canon(c) for c in p))
    if t == "dict":
        return (t, tuple((k, canon(p[k])) for k in sorted(p, key=lambda k: k.encode())))
    if t in ("h32", "h64"):
        return (t, tuple((k, canon(p[k])) for k in sorted(p)))
    return v


def byml(root, be=True, version=7):
    e = ">" if be else "<"
    keys, strs = set(), set()

    def walk(v):
        t, p = v
        if t == "dict":
            keys.update(p)
        if t == "str":
            strs.add(p)
        if t in CONTAINERS:
            for c in children(v):
                walk(c)
    if root is not None:
        walk(root)
    keys = sorted(keys, key=lambda s: s.encode())
    strs = sorted(strs, key=lambda s: s.encode())
    kidx = {k: i for i, k in enumerate(keys)}
    sidx = {s: i for i, s in enumerate(strs)}
    out = bytearray(16)

    def table(items):
        if not items:
            return 0
        start = len(out)
        enc = [s.encode() + b"\0" for s in items]
        out.extend(bytes([0xC2]) + len(items).to_bytes(3, "big" if be else "little"))
        pos = 4 + 4 * (len(items) + 1)
        for s in enc:
            out.extend(struct.pack(e + "I", pos))
            pos += len(s)
        out.extend(struct.pack(e + "I", pos))
        for s in enc:
            out.extend(s)
        out.extend(bytes(-len(out) % 4))
        return start
    ko, so = table(keys), table(strs)
    order, seen, wides = [], {}, {}

    def visit(v):
        c = canon(v)
        if c in seen:
            return
        seen[c] = None
        order.append(v)
        for ch in children(v):
            if ch[0] in CONTAINERS:
                visit(ch)
            elif ch[0] in WIDE and ch not in wides:
                wides[ch] = None
    if root is not None:
        visit(root)
    for w in wides:
        wides[w] = len(out)
        t, p = w
        if t == "bin":
            out.extend(struct.pack(e + "I", len(p)) + p + bytes(-len(p) % 4))
        else:
            out.extend(struct.pack(e + ("q" if t == "i64" else "Q"), p))
    pos = len(out)
    ro = pos if root is not None else 0

    def size(v):
        t, p = v
        n = len(p)
        if t == "arr":
            return 4 + align(n, 4) + 4 * n
        if t == "dict":
            return 4 + 8 * n
        return 4 + n * (12 if t == "h64" else 8) + align(n, 4)
    for v in order:
        seen[canon(v)] = pos
        pos += size(v)

    def raw(v):
        t, p = v
        if t in CONTAINERS:
            return seen[canon(v)]
        if t in WIDE:
            return wides[v]
        if t == "str":
            return sidx[p]
        if t == "null":
            return 0
        if t == "bool":
            return int(p)
        return p & 0xFFFFFFFF
    u24 = (lambda n: n.to_bytes(3, "big" if be else "little"))
    for v in order:
        t, p = v
        out.extend(bytes([TYPES[t]]) + u24(len(p)))
        if t == "arr":
            out.extend(bytes(TYPES[c[0]] for c in p) + bytes(-len(p) % 4))
            out.extend(b"".join(struct.pack(e + "I", raw(c)) for c in p))
        elif t == "dict":
            for k in sorted(p, key=lambda k: k.encode()):
                out.extend(u24(kidx[k]) + bytes([TYPES[p[k][0]]]) + struct.pack(e + "I", raw(p[k])))
        else:
            ks = sorted(p)
            for k in ks:
                out.extend(struct.pack(e + ("Q" if t == "h64" else "I"), k) + struct.pack(e + "I", raw(p[k])))
            out.extend(bytes(TYPES[p[k][0]] for k in ks) + bytes(-len(p) % 4))
    out[0:16] = (b"BY" if be else b"YB") + struct.pack(e + "HIII", version, ko, so, ro)
    return bytes(out)


# ---- MSBT (UTF-16 little-endian, as the game's): messages [(label, raw text)], attributes optional
def label_hash(label, buckets):
    h = 0
    for c in label.encode():
        h = (h * 0x492 + c) & 0xFFFFFFFF
    return h % buckets


def msbt(messages, buckets=7, attrs=None):
    def section(mag, body):
        b = mag + struct.pack("<I", len(body)) + bytes(8) + body
        return b + b"\xab" * (-len(b) % 16)
    groups = [[] for _ in range(buckets)]
    for i, (lbl, _) in enumerate(messages):
        groups[label_hash(lbl, buckets)].append((lbl, i))
    lbl = bytearray(struct.pack("<I", buckets))
    pos = 4 + 8 * buckets
    for g in groups:
        lbl += struct.pack("<II", len(g), pos)
        pos += sum(1 + len(n.encode()) + 4 for n, _ in g)
    for g in groups:
        for n, i in g:
            lbl += bytes([len(n.encode())]) + n.encode() + struct.pack("<I", i)
    txt = bytearray(struct.pack("<I", len(messages)))
    pos = 4 + 4 * len(messages)
    for _, t in messages:
        txt += struct.pack("<I", pos)
        pos += len(t)
    for _, t in messages:
        txt += t
    secs = [section(b"LBL1", bytes(lbl))]
    if attrs is not None:
        secs.append(section(b"ATR1", struct.pack("<II", len(messages), len(attrs[0]) if attrs else 0) + b"".join(attrs)))
    secs.append(section(b"TXT2", bytes(txt)))
    body = b"".join(secs)
    head = b"MsgStdBn" + b"\xff\xfe" + bytes(2) + bytes([1, 3]) + struct.pack("<H", len(secs)) + bytes(2)
    head += struct.pack("<I", 0x20 + len(body)) + bytes(10)
    return head + body


def T(s):
    return s.encode("utf-16-le") + b"\0\0"


def msbt_labels(b):
    """{label: (bucket, index)} and the texts, read back with this test's own reader"""
    off, labels, texts = 0x20, {}, []
    while off + 16 <= len(b):
        mag, sz = b[off:off + 4], struct.unpack_from("<I", b, off + 4)[0]
        body = b[off + 16:off + 16 + sz]
        if mag == b"LBL1":
            nb = struct.unpack_from("<I", body)[0]
            for g in range(nb):
                cnt, p = struct.unpack_from("<II", body, 4 + 8 * g)
                for _ in range(cnt):
                    n = body[p]
                    labels[body[p + 1:p + 1 + n].decode()] = (g, struct.unpack_from("<I", body, p + 1 + n)[0], nb)
                    p += 1 + n + 4
        elif mag == b"TXT2":
            cnt = struct.unpack_from("<I", body)[0]
            offs = list(struct.unpack_from("<%dI" % cnt, body, 4)) + [sz]
            texts = [body[offs[i]:offs[i + 1]] for i in range(cnt)]
        off += 16 + align(sz, 16)
    return {k: (g, texts[i], nb) for k, (g, i, nb) in labels.items()}


# ---- SARC: {name: bytes}, written sorted by name hash, data aligned to a
def sarc_hash(name, key=0x65):
    h = 0
    for c in name.encode():
        h = (h * key + (c - 256 if c >= 128 else c)) & 0xFFFFFFFF
    return h


def sarc(files, a=8):
    names = sorted(files, key=lambda n: (sarc_hash(n), n.encode()))
    sfat = bytearray(b"SFAT" + struct.pack("<HHI", 0xC, len(names), 0x65))
    sfnt = bytearray(b"SFNT" + struct.pack("<HH", 8, 0))
    name_tab, data, d = bytearray(), bytearray(), 0
    for n in names:
        d = align(d, a)
        sfat += struct.pack("<IIII", sarc_hash(n), 0x01000000 | (len(name_tab) // 4), d, d + len(files[n]))
        data += bytes(d - len(data)) + files[n]
        d += len(files[n])
        name_tab += n.encode() + b"\0"
        name_tab += bytes(-len(name_tab) % 4)
    head_n = 0x14 + len(sfat) + len(sfnt) + len(name_tab)
    start = align(head_n, a)
    body = bytes(sfat) + bytes(sfnt) + bytes(name_tab) + bytes(start - head_n) + bytes(data)
    return b"SARC" + struct.pack("<HHIIHH", 0x14, 0xFEFF, start + len(data), start, 0x100, 0) + body


# ---- the harness: the formats and merges on plain files, and the file level with stand-ins for zs.c
HARNESS = r"""
#include "mod_merge.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void hos_log(const char *fmt, ...) { va_list a; va_start(a, fmt); printf("log: "); vprintf(fmt, a); printf("\n"); va_end(a); }
int64_t hos_now_ns(void) { return 0; }
static uint8_t *slurp(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = (uint8_t *)malloc(*n + 1);
    if (b && fread(b, 1, *n, f) != *n) { free(b); b = NULL; }
    fclose(f);
    return b;
}
static int spit(const char *p, const uint8_t *b, size_t n) {
    FILE *f = fopen(p, "wb");
    if (!f) return 0;
    fwrite(b, 1, n, f);
    fclose(f);
    return 1;
}
/* (zs.c's stand-ins: the files here are plain) */
uint8_t *hos_zs_read(const char *path, size_t *n, size_t limit) { (void)limit; return slurp(path, n); }
int hos_zs_write(const char *path, const uint8_t *d, size_t n) { return spit(path, d, n); }
int main(int argc, char **argv) {
    char why[256] = "";
    size_t n = 0, k = 0;
    if (argc == 5 && !strcmp(argv[1], "rt")) {   /* rt byml|sarc|msbt in out */
        uint8_t *b = slurp(argv[3], &n), *o = NULL;
        if (!b) return 3;
        if (!strcmp(argv[2], "byml")) o = hos_byml_roundtrip(b, n, &k, why, sizeof why);
        else if (!strcmp(argv[2], "sarc")) o = hos_sarc_roundtrip(b, n, &k, why, sizeof why);
        else o = hos_msbt_roundtrip(b, n, &k, why, sizeof why);
        printf("%s\n", o ? "ok" : why);
        return o && spit(argv[4], o, k) ? 0 : 1;
    }
    if (argc >= 5 && (!strcmp(argv[1], "gd") || (argc >= 6 && !strcmp(argv[1], "mals")))) {   /* gd out game mods...; mals out game base|- mods... */
        const int gd = !strcmp(argv[1], "gd"), first = gd ? 4 : 5, cnt = argc - first;
        size_t gn = 0, bn = 0, mn[8];
        const uint8_t *m[8];
        uint8_t *g = slurp(argv[3], &gn), *base = !gd && strcmp(argv[4], "-") ? slurp(argv[4], &bn) : NULL;
        for (int i = 0; i < cnt && i < 8; i++) m[i] = slurp(argv[first + i], &mn[i]);
        uint8_t *o = gd ? hos_merge_gamedata(g, gn, m, mn, cnt, &k, why, sizeof why)
                        : hos_merge_mals(g, gn, base, bn, m, mn, cnt, &k, why, sizeof why);
        printf("%s\n", o ? "ok" : why);
        return o && spit(argv[2], o, k) ? 0 : 1;
    }
    if (argc >= 7 && !strcmp(argv[1], "file")) {   /* file rel game texts|- cache_dir mods... */
        char out[1024] = "";
        const int r = hos_mod_merge_file(argv[2], argv[3], strcmp(argv[4], "-") ? argv[4] : NULL,
                                         (const char *const *)argv + 6, argc - 6, argv[5], out, sizeof out);
        printf("result %d %s\n", r, r ? out : "");
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "kind")) { printf("%d\n", hos_mod_merge_kind(argv[2])); return 0; }
    if (argc == 2 && !strcmp(argv[1], "on")) { printf("%d\n", hos_mod_merge_on()); return 0; }
    return 2;
}
"""


class Harness:
    def __init__(self, cc, extra, tmp):
        self.tmp = tmp
        c = tmp / "harness.c"
        c.write_text(HARNESS, encoding="utf-8")
        self.exe = tmp / ("harness.exe" if os.name == "nt" or any("mingw" in a for a in extra) else "harness")
        subprocess.run([cc, *extra, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "host"), str(c),
                        str(ROOT / "host/mod_merge.c"), "-o", str(self.exe)], check=True)
        self.n = 0

    def file(self, data, name=None):
        self.n += 1
        p = self.tmp / (name or "f%d" % self.n)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
        return str(p)

    def run(self, *args, env=None):
        r = subprocess.run([str(self.exe), *map(str, args)], capture_output=True, text=True, timeout=60,
                           env=dict(os.environ, **(env or {})))
        return r.returncode, r.stdout

    def roundtrip(self, kind, data):
        out = self.tmp / ("rt%d" % self.n)
        rc, log = self.run("rt", kind, self.file(data), out)
        check(rc == 0, "%s round trip refused: %s" % (kind, log))
        return out.read_bytes()

    def merge(self, kind, game, mods, base=None):
        out = self.tmp / ("m%d" % self.n)
        args = [kind, out, self.file(game)] + ([self.file(base) if base else "-"] if kind == "mals" else [])
        rc, log = self.run(*args, *[self.file(m) for m in mods])
        return (out.read_bytes() if rc == 0 else None), log


def byml_checks(h):
    shared = A(I(1), U(2), S("x"))
    root = D(**{
        "bool": ("bool", True), "int": I(-5 & 0xFFFFFFFF), "f32": ("f32", 0x3FC00000), "u32": U(0xFFFFFFFF),
        "i64": ("i64", -(1 << 40)), "u64": ("u64", 1 << 63), "f64": ("f64", 0x400921FB54442D18), "null": ("null", 0),
        "bin": ("bin", b"\x01\x02\x03\x04\x05"), "str": S("café"), "empty": S(""),
        "arr": A(shared, shared, A(I(1), U(2), S("x")), ("u64", 1 << 63), ("bin", b"\x01\x02\x03\x04\x05")),
        "h32": ("h32", {7: S("seven"), 1: ("i64", 5), 0xFFFFFFFF: A()}),
        "h64": ("h64", {1 << 40: U(3), 2: D(a=I(1)), 9: ("f64", 0x400921FB54442D18)}),
        "nested": D(z=D(y=A(D(), A(), ("h32", {})))),
    })
    for be in (True, False):
        b = byml(root, be=be)
        check(h.roundtrip("byml", b) == b, "BYML (%s) round trip: not the same bytes" % ("big-endian" if be else "little-endian"))
    for what, doc in (("an empty dictionary", D()), ("no strings", A(I(1), A(U(2)))), ("no root", None)):
        b = byml(doc)
        check(h.roundtrip("byml", b) == b, "BYML round trip, %s: not the same bytes" % what)
    print("ok: BYML v7 round trips give the same bytes: every value type, both byte orders, shared containers, an empty root")


def entry(h, value, wide=False, **extra):
    d = {"Hash": ("u64", h) if wide else U(h), "DefaultValue": I(value), "ResetTypeValue": I(1)}
    d.update(extra)
    return ("dict", d)


def gamedata_checks(h):
    meta = D(SaveDataSize=A(I(100)), FormatVersion=I(1))
    game = D(Data=D(
        Bool=A(entry(10, 0), entry(20, 0), entry(30, 0), entry(40, 0)),        # (sorted by Hash: stays sorted)
        Int=A(entry(7, 1), entry(3, 1), entry(5, 1)),                           # (not sorted: added ones at the end)
        Bool64bitKey=A(entry(1 << 40, 0, True), entry(1 << 41, 0, True)),
    ), MetaData=meta)
    mod_a = D(Data=D(
        Bool=A(entry(10, 0), entry(20, 0), entry(30, 0), entry(40, 0), entry(15, 1), entry(50, 1)),
        Int=A(entry(7, 2), entry(3, 1), entry(5, 1), entry(100, 1)),
        Bool64bitKey=A(entry(1 << 40, 0, True), entry(1 << 41, 0, True), entry(3 << 40, 1, True)),
    ), MetaData=D(SaveDataSize=A(I(120)), FormatVersion=I(1)))
    mod_b = D(Data=D(
        Bool=A(entry(10, 0), entry(30, 0), entry(15, 2), entry(25, 1)),           # (lacks 20 and 40: they stay)
        Int=A(entry(7, 3), entry(9, 1)),                                          # (7 again: the later mod wins)
        Vector3=A(entry(1, 0)),                                                   # (a type only it has)
    ), MetaData=meta)                                                            # (as the game's: mod A's stays)
    want = D(Data=D(
        Bool=A(entry(10, 0), entry(15, 2), entry(20, 0), entry(25, 1), entry(30, 0), entry(40, 0), entry(50, 1)),
        Int=A(entry(7, 3), entry(3, 1), entry(5, 1), entry(100, 1), entry(9, 1)),
        Bool64bitKey=A(entry(1 << 40, 0, True), entry(1 << 41, 0, True), entry(3 << 40, 1, True)),
        Vector3=A(entry(1, 0)),
    ), MetaData=D(SaveDataSize=A(I(120)), FormatVersion=I(1)))
    got, log = h.merge("gd", byml(game), [byml(mod_a), byml(mod_b)])
    check(got == byml(want), "GameData list merge: not the expected file\n" + log)
    got, log = h.merge("gd", byml(game), [byml(game)])
    check(got == byml(game), "GameData list merge of a mod that changes nothing: not the game's file\n" + log)
    print("ok: GameData list merge: added and changed entries, the later mod wins, sorted arrays stay sorted, others "
          "added at the end, entries a mod lacks kept, a type only a mod has, MetaData from the mod that changes it")


def msbt_checks(h):
    msgs = [("Label%02d" % i, T("text %d" % i)) for i in range(12)]
    for what, b in (("plain", msbt(msgs)), ("one bucket", msbt(msgs, 1)), ("101 buckets", msbt(msgs, 101)),
                    ("attributes", msbt(msgs, attrs=[bytes([i, 0, 0, 1]) for i in range(12)])), ("empty", msbt([]))):
        check(h.roundtrip("msbt", b) == b, "MSBT round trip, %s: not the same bytes" % what)
    for what, files, a in (("alignment 8", {"A.msbt": msbt(msgs), "b/c.bin": b"\x01\x02\x03", "Z.msbt": msbt(msgs[:3])}, 8),
                           ("alignment 4", {"x": b"12345", "yé": b"6", "z": b"78"}, 4), ("empty", {}, 8)):
        b = sarc(files, a)
        check(a == 8 or struct.unpack_from("<I", b, 12)[0] % 8 == 4, "SARC alignment 4: its data offset reads as a larger one")
        check(h.roundtrip("sarc", b) == b, "SARC round trip, %s: not the same bytes" % what)
    print("ok: MSBT and SARC round trips give the same bytes (buckets, attributes, alignments 8 and 4, empty)")

    game_m = msbt(msgs)
    a = [(l, T("mod A") if l == "Label03" else t) for l, t in msgs] + [("NewA", T("added by A"))]
    b = [(l, T("mod B") if l in ("Label03", "Label05") else t) for l, t in msgs[:8]] + [("NewB", T("added by B"))]
    want = [(l, {"Label03": T("mod B"), "Label05": T("mod B")}.get(l, t)) for l, t in msgs]
    want += [("NewA", T("added by A")), ("NewB", T("added by B"))]
    game = sarc({"Msg/A.msbt": game_m, "Msg/data.bin": b"game", "Msg/same.msbt": msbt(msgs[:2])})
    mod_a = sarc({"Msg/A.msbt": msbt(a), "Msg/data.bin": b"mod A", "Msg/same.msbt": msbt(msgs[:2]),
                  "Msg/new.msbt": msbt(msgs[:1])})
    mod_b = sarc({"Msg/A.msbt": msbt(b), "Msg/data.bin": b"mod B", "Msg/other.bin": b"new"})
    got, log = h.merge("mals", game, [mod_a, mod_b])
    expect = sarc({"Msg/A.msbt": msbt(want), "Msg/data.bin": b"mod B", "Msg/same.msbt": msbt(msgs[:2]),
                   "Msg/new.msbt": msbt(msgs[:1]), "Msg/other.bin": b"new"})
    check(got == expect, "message archive merge: not the expected file\n" + log)
    inner = sarc_files(got)["Msg/A.msbt"]
    labels = msbt_labels(inner)
    check(all(g == label_hash(lbl, nb) for lbl, (g, _, nb) in labels.items()) and len(labels) == 14,
          "merged MSBT: a label outside its hash bucket")
    check(labels["Label03"][1] == T("mod B") and labels["NewA"][1] == T("added by A") and labels["Label09"][1] == T("text 9"),
          "merged MSBT: the labels' texts")
    print("ok: message archive merge: a new label, a changed one, the later mod wins, untouched labels kept, hash buckets "
          "right; other inner files whole, the later mod winning; new inner files added")

    # an MSBT with no label buckets (a label added to it would have none to go in): refused, served whole
    zero = msbt([], 0)
    rc, log = h.run("rt", "msbt", h.file(zero), h.tmp / "rt-zero")
    check(rc != 0, "an MSBT with no label buckets: read as a good one")
    got, log = h.merge("mals", game, [mod_a, sarc({"Msg/A.msbt": zero})])
    check(got is not None and sarc_files(got)["Msg/A.msbt"] == zero and "Msg/new.msbt" in sarc_files(got),
          "an MSBT with no label buckets in a mod: not its file whole\n" + log)
    print("ok: an MSBT with no label buckets is not merged into: the mod's file is taken whole")

    # the PC wording as the base: what a mod changes against the game's goes onto it, the rest stays the PC's
    texts = sarc({"Msg/A.msbt": msbt([(l, T("PC wording") if l == "Label01" else t) for l, t in msgs]),
                  "Msg/data.bin": b"game"})
    mod = sarc({"Msg/A.msbt": msbt(msgs + [("NewA", T("added by A"))])})
    got, log = h.merge("mals", game, [mod], base=texts)
    labels = msbt_labels(sarc_files(got)["Msg/A.msbt"])
    check(labels["Label01"][1] == T("PC wording") and labels["NewA"][1] == T("added by A"),
          "the PC wording as the base: a label the mod leaves as the game's lost the PC wording\n" + log)
    mod = sarc({"Msg/A.msbt": msbt([(l, T("mod") if l == "Label01" else t) for l, t in msgs])})
    got, log = h.merge("mals", game, [mod], base=texts)
    check(msbt_labels(sarc_files(got)["Msg/A.msbt"])["Label01"][1] == T("mod"), "the PC wording as the base: a mod's change")
    print("ok: the PC wording as the base: a label reworded there that a mod leaves as the game's keeps it; one the mod "
          "changes takes the mod's")
    return game, mod_a, mod_b


def sarc_files(b):
    hs = struct.unpack_from("<H", b, 4)[0]
    cnt, data = struct.unpack_from("<H", b, hs + 6)[0], struct.unpack_from("<I", b, 12)[0]
    nodes, out = hs + 12, {}
    names = nodes + 16 * cnt + 8
    for i in range(cnt):
        _, attr, s, e = struct.unpack_from("<IIII", b, nodes + 16 * i)
        at = names + (attr & 0xFFFF) * 4
        out[b[at:b.index(0, at)].decode()] = b[data + s:data + e]
    return out


def file_checks(h, game, mod_a, mod_b):
    tmp = h.tmp / "files"
    rel = "Mals/USen.Product.110.sarc.zs"
    g, a, b = h.file(game, "files/romfs/" + rel), h.file(mod_a, "files/a/" + rel), h.file(mod_b, "files/b/" + rel)
    cache = str(tmp / "modcache") + "/"
    rc, log = h.run("file", rel, g, "-", cache, a, b)
    out = tmp / "modcache/merge" / rel
    check(("result 1 " + str(out).replace("\\", "/")) in log.replace("\\", "/") and out.exists(), "the merged file: " + log)
    merged = out.read_bytes()
    rc, log = h.run("file", rel, g, "-", cache, a, b)
    check("result 1" in log and "as at the last start" in log, "the merged file is not reused at the next start: " + log)
    Path(b).write_bytes(sarc({"Msg/data.bin": b"mod B again"}))   # (another size: a time may not move in a second)
    rc, log = h.run("file", rel, g, "-", cache, a, b)
    check("result 1" in log and "as at the last start" not in log and out.read_bytes() != merged, "a changed input is not merged again: " + log)
    bad = h.file(b"not an archive", "files/bad/" + rel)
    rc, log = h.run("file", rel, g, "-", cache, a, bad)
    check("result 0" in log and "not merged, the last mod's file is served" in log, "a file that does not parse: " + log)
    rc, log = h.run("file", rel, g, "-", cache, g)
    check("result 0" in log and "served as it is" in log, "a merge equal to the winner's file: " + log)
    gd = "GameData/GameDataList.Product.110.byml.zs"
    gg = h.file(byml(D(Data=D(Bool=A(entry(1, 0))))), "files/romfs/" + gd)
    gb = h.file(b"BY\0\7" + bytes(12), "files/bad/" + gd)
    rc, log = h.run("file", gd, gg, "-", cache, a, gb)
    check("result 0" in log and "mod 1" in log, "a GameData list that does not parse: " + log)
    for key, kind in (("gamedata/gamedatalist.product.110.byml.zs", 1), ("mals/usen.product.110.sarc.zs", 2),
                      ("mals/sub/usen.sarc.zs", 0), ("gamedata/other.byml.zs", 0), ("ui/x.sarc.zs", 0)):
        check(h.run("kind", key)[1].strip() == str(kind), "the merge of %s" % key)
    check(h.run("on", env={"HOS_MOD_MERGE": "0"})[1].strip() == "0" and h.run("on", env={"HOS_MOD_MERGE": "1"})[1].strip() == "1",
          "HOS_MOD_MERGE=0")
    print("ok: the file level: merged into the cache, reused while the inputs are the same, merged again when one changes; "
          "the winner's file where a file does not parse or the merge equals it; which paths merge; HOS_MOD_MERGE=0")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--cc", default="gcc")
    p.add_argument("--cc-arg", action="append", default=[], help="another argument for the compiler (e.g. --target=...)")
    a = p.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        h = Harness(a.cc, a.cc_arg, Path(tmp))
        byml_checks(h)
        gamedata_checks(h)
        game, mod_a, mod_b = msbt_checks(h)
        file_checks(h, game, mod_a, mod_b)
    return 0


if __name__ == "__main__":
    sys.exit(main())
