#!/usr/bin/env python3
"""Builds the static FFmpeg libraries of a configured tree without make.

usage: ffmake.py FFMPEG_TREE [library ...]

Reads the object lists of FFmpeg's own Makefiles and the flags configure
wrote, then compiles in parallel and archives. Only C objects are supported :
configure with --disable-x86asm. Objects newer than their source are kept, and
everything is rebuilt when a header or config changes.
"""
import concurrent.futures, os, re, shlex, subprocess, sys
from pathlib import Path


def variables(path, known):
    """The small part of make that FFmpeg's object lists need."""
    text = path.read_text(encoding="utf-8").replace("\\\n", " ")
    skip = []
    for line in text.splitlines():
        line = re.sub(r"(?<!\\)#.*", "", line) if not line.startswith("\t") else ""
        word = line.strip()
        if re.match(r"(ifdef|ifndef|ifeq|ifneq)\b", word):
            kind, _, rest = word.partition(" ")
            if kind in ("ifdef", "ifndef"):
                skip.append((not known.get(rest.strip())) == (kind == "ifdef"))
            else:
                skip.append(True)
            continue
        if word == "else" and skip:
            skip[-1] = not skip[-1]
            continue
        if word == "endif" and skip:
            skip.pop()
            continue
        if any(skip):
            continue
        match = re.match(r"([\w.$()!-]+)\s*(\+=|:=|\?=|=)\s*(.*)$", word)
        if match:
            name, operator, value = expand(match[1], known), match[2], match[3].strip()
            if operator == "+=":
                known[name] = (known.get(name, "") + " " + value).strip()
            elif operator != "?=" or name not in known:
                known[name] = value
    return known


def expand(value, known, depth=0):
    if depth > 20:
        raise SystemExit("recursive make variable: " + value)
    def replace(match):
        found = expand(known.get(match[1], ""), known, depth + 1)
        if match[2] is None:
            return found
        # $(NAME:before%after=new%end)
        (before, after), (new, end) = match[2].split("%"), match[3].split("%")
        return " ".join(new + word[len(before):len(word) - len(after)] + end for word in found.split())
    return re.sub(r"\$\((!?[\w.-]+)(?::([^=()]*%[^=()]*)=([^()]*%[^()]*))?\)", replace, value)


def main():
    root = Path(sys.argv[1]).resolve()
    config = variables(root / "ffbuild" / "config.mak", {})
    libraries = sys.argv[2:] or ["avutil", "swresample", "swscale", "avcodec", "avformat", "avfilter"]
    cc, ar = shlex.split(config["CC"]), shlex.split(config["AR"])
    if os.name == "nt" and cc[0] in ("emcc", "emar"):
        cc[0], ar[0] = cc[0] + ".bat", ar[0] + ".bat"
    flags = shlex.split(expand(config.get("CPPFLAGS", "") + " " + config.get("CFLAGS", ""), config))
    flags = [f for f in flags if f not in ("-MMD", "-MP")]
    version = root / "libavutil" / "ffversion.h"
    if not version.exists():
        number = (root / "RELEASE").read_text().strip()
        version.write_text(f'#ifndef AVUTIL_FFVERSION_H\n#define AVUTIL_FFVERSION_H\n#define FFMPEG_VERSION "{number}"\n#endif\n')
    newest = max(p.stat().st_mtime for p in [*root.rglob("*.h"), root / "ffbuild" / "config.mak"])
    jobs, archives = [], []
    for library in libraries:
        folder = "lib" + library
        if config.get("CONFIG_" + library.upper()) != "yes":
            continue
        known = variables(root / folder / "Makefile", dict(config))
        arch = root / folder / config["ARCH"] / "Makefile"
        if arch.exists():
            known = variables(arch, known)
        known = variables(root / "ffbuild" / "arch.mak", known)
        lists = ("OBJS", "OBJS-yes", "STLIBOBJS", "STLIBOBJS-yes")
        names = expand(" ".join(known.get(n, "") for n in lists), known).split()
        objects = []
        for name in dict.fromkeys(names):
            source = (root / folder / name).with_suffix(".c")
            if not source.exists():
                raise SystemExit(f"no C source for {folder}/{name}")
            target = source.with_suffix(".o")
            objects.append(target)
            if target.exists() and target.stat().st_mtime > max(newest, source.stat().st_mtime):
                continue
            extra = ["-DHAVE_AV_CONFIG_H", "-DBUILDING_" + library]
            if name == "zsx_core.o":
                extra += ["-DZSX_LIBRARY", "-Dmain=zsx_cli_main"]
            if name.startswith(("zsx_fast", "zsx_light")):
                extra += ["-O3"]
            relative = source.relative_to(root).as_posix()
            jobs.append([*cc, "-I.", "-I./", *flags, *extra, "-w", "-c", relative, "-o", relative[:-1] + "o"])
        archives.append((root / folder / f"{folder}.a", objects))

    def run(command):
        done = subprocess.run(command, cwd=root, capture_output=True, text=True)
        return done.returncode, command, done.stderr

    failed = 0
    with concurrent.futures.ThreadPoolExecutor(int(os.environ.get("JOBS") or os.cpu_count() or 2)) as pool:
        for code, command, error in pool.map(run, jobs):
            if code:
                failed += 1
                if failed <= 5:
                    print(command[-3], error[-1500:], sep="\n", file=sys.stderr)
    if failed:
        raise SystemExit(f"{failed} of {len(jobs)} files failed")
    for archive, objects in archives:
        archive.unlink(missing_ok=True)
        response = archive.with_suffix(".rsp")
        response.write_text("\n".join(o.relative_to(root).as_posix() for o in objects))
        subprocess.run([*ar, "rcs", archive.relative_to(root).as_posix(), "@" + response.relative_to(root).as_posix()], cwd=root, check=True)
    print(f"compiled {len(jobs)} files, archived {len(archives)} libraries")


if __name__ == "__main__":
    main()
