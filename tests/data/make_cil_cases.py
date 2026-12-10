"""Builds the .NET assemblies in exe/: one small C# library of classes whose methods call each other, read fields,
load strings, create objects and catch exceptions, as an AnyCPU (PE32) and an x64 (PE32+) image of IL alone, each
with edited versions, for the round-trip tests of executable-aware patches.

usage: make_cil_cases.py <dotnet> <csc.dll> <reference folder>
for example: make_cil_cases.py dotnet "C:/Program Files/dotnet/sdk/9.0.319/Roslyn/bincore/csc.dll"
             "C:/Program Files/dotnet/packs/Microsoft.NETCore.App.Ref/9.0.21/ref/net9.0"
Run with Python 3.12 or newer."""

import random
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / "exe"
CLASSES = 24


def cls(i, ids, salt=0):
    r = random.Random(i * 7919 + salt)
    nxt = ids[(ids.index(i) + 1) % len(ids)]
    other = ids[r.randrange(len(ids))]
    lines = [f"public class C{i} {{",
             f"  public static int S{i} = {r.randrange(100)};",
             f"  public string L = \"label {i} {salt}\";",
             f"  public int M0(int x) {{ try {{ return x + S{i} + L.Length + new C{nxt}().M1(x - 1); }}"
             f" catch (InvalidOperationException) {{ return {r.randrange(9)}; }} }}",
             f"  public int M1(int x) {{ var l = new List<int> {{ x, {r.randrange(50)} }}; "
             f"return l.Count + \"text {i} {salt}\".Length + C{other}.S{other}; }}",
             f"  public static T Pick<T>(T a, T b, int k) => k > {r.randrange(5)} ? a : b;",
             f"  public int M2(int x) => Pick(x, C{nxt}.S{nxt}, x) + C{nxt}.S{nxt};",
             "}"]
    return "\n".join(lines)


def program(ids, edited=(), extra=0):
    out = ["using System;", "using System.Collections.Generic;", "namespace App {"]
    if extra:
        out.append("public static class Extra { public static readonly string[] Words = { " +
                   ", ".join(f"\"word {k}\"" for k in range(extra)) + " }; }")
    out += [cls(i, ids, salt=1 if i in edited else 0) for i in ids]
    out.append("}")
    return "\n".join(out) + "\n"


def main():
    dotnet, csc, refs = sys.argv[1], sys.argv[2], Path(sys.argv[3])
    base = list(range(CLASSES))
    edits = {
        "base": dict(ids=base),
        "shifted": dict(ids=[100] + base),
        "inserted": dict(ids=base[:12] + [100, 101] + base[12:]),
        "removed": dict(ids=[i for i in base if i not in (10, 11)]),
        "edited": dict(ids=base, edited=set(base[::5])),
        "moved": dict(ids=base, extra=40),
        "mixed": dict(ids=[100] + [i for i in base if i != 11], edited=set(base[::6]), extra=20),
    }
    OUT.mkdir(exist_ok=True)
    references = [f"-r:{refs / name}" for name in ("System.Runtime.dll", "System.Collections.dll")]
    with tempfile.TemporaryDirectory() as folder:
        for kind, platform in (("cil", "anycpu"), ("cil-x64", "x64")):
            for name, edit in edits.items():
                source = Path(folder) / f"{kind}-{name}.cs"
                source.write_text(program(**edit))
                subprocess.run([dotnet, csc, "-nologo", "-noconfig", "-nostdlib", "-target:library", "-deterministic",
                                "-optimize+", "-debug-", f"-platform:{platform}", *references,
                                f"-out:{OUT / f'{kind}-{name}.dll'}", str(source)], check=True)


if __name__ == "__main__":
    main()
