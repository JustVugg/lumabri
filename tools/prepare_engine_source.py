"""Prepare a bounded build-source copy, never a copy of local model data.

Works with source archives too: Git metadata is not required. The destination
is replaced only after all source inputs have been copied successfully.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile

# The Colibri release this Lumabri is built and tested against. Lumabri adapts
# a copy of the engine's sources at named anchors; another release moves them,
# and the build then stops deep inside a patch with a message nobody can act
# on. --check-version stops first and says which release to use.
SUPPORTED_VERSION = "2.1.0"
SUPPORTED_COMMIT = "704a3f68184b78367a04cb5526e428dc2f90f05b"
SUPPORTED_GET = (f"git clone --branch v{SUPPORTED_VERSION} https://github.com/JustVugg/colibri.git")

SOURCE_SUFFIXES = {".c", ".h", ".cc", ".hh", ".cpp", ".hpp", ".cxx", ".hxx",
                   ".inc", ".cu", ".cuh", ".s", ".S", ".m", ".mm", ".metal",
                   ".mk", ".cmake", ".py", ".sh", ".pl", ".awk", ".ps1", ".bat"}
SKIP_DIRS = {".git", "build", ".cache", "__pycache__", ".venv", "venv",
             "node_modules", "models", "checkpoints"}
DATA_SUFFIXES = {".safetensors", ".gguf", ".ggml", ".bin", ".pt", ".pth", ".ckpt",
                 ".onnx", ".npy", ".npz", ".json", ".o", ".a", ".so", ".dylib",
                 ".dll", ".exe", ".pdb", ".pyc"}
MARKER = ".lumabri-source-copy"
MAGIC = "lumabri-source-copy-v1\n"
MAX_BYTES = 256 * 1024 * 1024
MAX_ENTRIES = 100000
LEGACY_OUTPUT = Path(__file__).resolve().parents[1] / "build/segment-hybrid-colibri"


def is_source(name):
    if Path(name).suffix.lower() in DATA_SUFFIXES:
        return False
    return (Path(name).suffix in SOURCE_SUFFIXES or name == "CMakeLists.txt" or
            name == "Makefile" or name.startswith("Makefile.") or
            name in {"LICENSE", "LICENSE.txt", "LICENSE.md", "COPYING", "NOTICE", "NOTICE.txt"})


def regular(path):
    try:
        return stat.S_ISREG(path.lstat().st_mode)
    except FileNotFoundError:
        return False


def owned_output(path):
    marker = path / MARKER
    if regular(marker) and marker.stat().st_size == len(MAGIC):
        return marker.read_text() == MAGIC
    # Migrate only the exact historical generated directory, never an arbitrary
    # folder containing a file coincidentally named .prepared.
    return (path == LEGACY_OUTPUT.resolve() and regular(path / ".prepared") and
            regular(path / "segment_runtime.h") and regular(path / "edge_runtime.h"))


def read_source(source, remaining, consume):
    before = source.lstat()
    if not stat.S_ISREG(before.st_mode):
        raise ValueError(f"source input is not a regular file: {source}")
    if before.st_size > remaining:
        raise ValueError("source copy exceeds the 256 MiB build-input limit")
    fd = os.open(source, os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0))
    with os.fdopen(fd, "rb") as inp:
        opened = os.fstat(inp.fileno())
        if ((opened.st_dev, opened.st_ino, opened.st_size) !=
                (before.st_dev, before.st_ino, before.st_size) or not stat.S_ISREG(opened.st_mode)):
            raise ValueError(f"source changed before copying: {source}")
        left = opened.st_size
        while left:
            block = inp.read(min(left, 1024 * 1024))
            if not block:
                raise ValueError(f"source shrank during reading: {source}")
            consume(block)
            left -= len(block)
        after = os.fstat(inp.fileno())
        if (inp.read(1) or after.st_size != opened.st_size or
                after.st_mtime_ns != opened.st_mtime_ns or after.st_ctime_ns != opened.st_ctime_ns):
            raise ValueError(f"source changed during reading: {source}")
    return opened


def copy_source(source, target, remaining):
    target.parent.mkdir(parents=True, exist_ok=True)
    with target.open("xb") as out:
        opened = read_source(source, remaining, out.write)
    target.chmod(stat.S_IMODE(opened.st_mode) & 0o777)
    os.utime(target, ns=(opened.st_atime_ns, opened.st_mtime_ns))
    return opened.st_size


def source_inputs(source):
    """The identical bounded input set for copying AND invalidation."""
    for name in ("Makefile", "segment_runtime.h", "edge_runtime.h"):
        if not regular(source / name):
            raise ValueError(f"missing regular Colibri build input: {name}")
    visited = 0
    def walk_error(error):
        raise error
    for parent, dirs, files in os.walk(source, followlinks=False, onerror=walk_error):
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS)
        visited += len(dirs) + len(files)
        if visited > MAX_ENTRIES:
            raise ValueError("too many entries in source tree")
        for name in dirs:
            if (Path(parent) / name).is_symlink():
                raise ValueError(f"source directory symlink is not allowed: {name}")
        for name in sorted(files):
            if is_source(name):
                yield Path(parent) / name


def fingerprint(source):
    source = Path(source).resolve(strict=True)
    digest = hashlib.sha256(b"LMB-COLIBRI-SOURCE-1\0")
    total = 0
    for path in source_inputs(source):
        name = os.fsencode(path.relative_to(source))
        digest.update(len(name).to_bytes(8, "little"))
        digest.update(name)
        content = hashlib.sha256()
        info = read_source(path, MAX_BYTES - total, content.update)
        total += info.st_size
        digest.update(info.st_size.to_bytes(8, "little"))
        digest.update((stat.S_IMODE(info.st_mode) & 0o777).to_bytes(4, "little"))
        digest.update(content.digest())
    return digest.hexdigest()


def prepare(source, output):
    source = Path(source).resolve(strict=True)
    raw_output = Path(output).absolute()
    if raw_output.is_symlink():
        raise ValueError("refusing a symlink destination")
    output = raw_output.resolve()
    if source == output or source in output.parents or output in source.parents:
        raise ValueError("source and destination must not overlap")
    for name in ("Makefile", "segment_runtime.h", "edge_runtime.h"):
        if not regular(source / name):
            raise ValueError(f"missing regular Colibri build input: {name}")
    if output.exists() and (not output.is_dir() or not owned_output(output)):
        raise ValueError("refusing to replace a directory not owned by this build")
    output.parent.mkdir(parents=True, exist_ok=True)
    stage = Path(tempfile.mkdtemp(prefix=".lumabri-source-", dir=output.parent))
    backup = None
    count = total = 0
    try:
        for path in source_inputs(source):
            total += copy_source(path, stage / path.relative_to(source), MAX_BYTES - total)
            count += 1
        (stage / MARKER).write_text(MAGIC)
        if output.exists():
            if output.is_symlink() or not owned_output(output):
                raise ValueError("destination ownership changed during preparation")
            backup = Path(tempfile.mkdtemp(prefix=".lumabri-old-source-", dir=output.parent))
            backup.rmdir()  # Only the empty temporary directory just created above.
            output.rename(backup)
        try:
            stage.rename(output)
        except OSError:
            if backup is not None:
                backup.rename(output)
                backup = None
            raise
        if backup is not None:
            shutil.rmtree(backup)  # Validated generated copy, never the input tree.
        return count, total
    finally:
        if stage.exists():
            shutil.rmtree(stage)


def engine_version(source):
    """The version the engine declares in c/version.py, or None."""
    try:
        text = (source / "version.py").read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError):
        return None
    found = re.search(r'^__version__\s*=\s*"([^"\n]{1,32})"\s*$', text, re.M)
    return found.group(1) if found else None


def engine_commit(source):
    """HEAD of the engine's own Git checkout, or None for an archive.

    Only a repository whose top level is the folder holding c/ counts: an
    archive unpacked inside some other checkout must not be judged by that
    checkout's commit."""
    try:
        top = subprocess.run(["git", "-C", str(source), "rev-parse", "--show-toplevel"],
                             capture_output=True, text=True, timeout=20)
        if top.returncode or Path(top.stdout.strip()).resolve() != source.parent.resolve():
            return None
        head = subprocess.run(["git", "-C", str(source), "rev-parse", "HEAD"],
                              capture_output=True, text=True, timeout=20)
    except (OSError, subprocess.SubprocessError):
        return None
    commit = head.stdout.strip()
    return commit if not head.returncode and re.fullmatch(r"[0-9a-f]{40}", commit) else None


def check_engine(source):
    version, commit = engine_version(source), engine_commit(source)
    if version == SUPPORTED_VERSION and commit in (None, SUPPORTED_COMMIT):
        return
    found = (f"Colibri {version}" if version else "a Colibri source without c/version.py") + \
            (f" at commit {commit[:12]}" if commit else "")
    raise ValueError(
        f"{source} is {found}.\n"
        f"This Lumabri is built and tested against Colibri v{SUPPORTED_VERSION} "
        f"(commit {SUPPORTED_COMMIT[:12]}); other releases change the places Lumabri adapts.\n"
        f"Get it beside Lumabri with:\n    {SUPPORTED_GET}\n"
        f"and build with ENGINE=./colibri/c. To try this engine anyway: make ... ENGINE_CHECK=off")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--output", type=Path)
    action.add_argument("--stamp", type=Path, help="update only when source contents/names/modes change")
    parser.add_argument("--check-version", action="store_true",
                        help=f"refuse an engine other than Colibri v{SUPPORTED_VERSION}")
    args = parser.parse_args()
    try:
        if args.check_version:
            check_engine(args.source.resolve(strict=True))
        if args.stamp is not None:
            from update_build_stamp import update
            source = args.source.resolve(strict=True)
            stamp = args.stamp.absolute()
            if stamp.is_symlink() or stamp.resolve() == source or source in stamp.resolve().parents:
                raise ValueError("source stamp must be outside the input tree and not a symlink")
            update(stamp, ["colibri-source-v1", str(source), fingerprint(source)])
            return 0
        count, size = prepare(args.source, args.output)
    except (OSError, ValueError) as error:
        print(f"Cannot prepare engine source: {error}", file=sys.stderr)
        return 1
    print(f"Engine source: {count} files, {size} bytes; checkpoints and build outputs excluded")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
