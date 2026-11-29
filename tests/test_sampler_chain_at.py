"""Both all-thread samplers give each sample its own time under HOS_CHAIN, without the game: a "# at <ns>" line
before the sample, which scripts/chain.py reads to lay the sample on the frame's path (without it, every sample of a
sweep takes the sweep's millisecond, and the threads are stopped one after another, a millisecond or more apart).

Source checks: the Windows sampler (sample_all_thread, host/mkw_glue.c) reads HOS_CHAIN once, takes the time while the
thread is stopped (after SuspendThread, before ResumeThread), never for HOS_SLOW_FRAMES' ring, and writes the line
before the sample's own; the Linux sampler (host/posix/prof.c) writes the same line; chain.py reads it.

python -I -B tests/test_sampler_chain_at.py
"""
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
from srccut import block, find  # noqa: E402

LINE = '"# at %lld\\n"'


def main():
    win = block((ROOT / "host" / "mkw_glue.c").read_text(encoding="utf-8"),
                "static DWORD WINAPI sample_all_thread(void *p)")
    assert 'const int at = getenv("HOS_CHAIN") != NULL;' in win, \
        "host/mkw_glue.c: sample_all_thread no longer reads HOS_CHAIN once"
    stop = find(win, "SuspendThread(th[i])")
    clock = find(win, "const int64_t at_ns = at && !ring ? hos_now_ns() : 0;")
    resume = find(win, "ResumeThread(th[i]);")
    assert stop < clock < resume, \
        "host/mkw_glue.c: a sample's time must be taken while its thread is stopped"
    write = find(win, "if (at_ns) fprintf(out, %s, (long long)at_ns);" % LINE)
    sample = find(win, "if (ring) hos_slow_sample(")
    assert resume < write < sample, \
        "host/mkw_glue.c: the \"# at\" line must come just before the sample it times"

    posix = (ROOT / "host" / "posix" / "prof.c").read_text(encoding="utf-8")
    assert 'const int at = getenv("HOS_CHAIN") != NULL;' in posix, "host/posix/prof.c no longer reads HOS_CHAIN"
    assert "if (at && !ring) fprintf(out, %s, (long long)hos_now_ns());" % LINE in posix, \
        "host/posix/prof.c no longer writes the \"# at\" line"

    chain = (ROOT / "scripts" / "chain.py").read_text(encoding="utf-8")
    assert 'if line.startswith("# at "):' in chain, "scripts/chain.py no longer reads the \"# at\" line"
    print("test_sampler_chain_at: ok")


if __name__ == "__main__":
    main()
