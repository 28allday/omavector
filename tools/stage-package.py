#!/usr/bin/env python3
"""Create a relocatable Linux package root without installing anything."""
from __future__ import annotations
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUNDLED = {
    "libOpenColorIO.so": "opencolorio", "libpystring.so": "pystring",
    "libyaml-cpp.so": "yaml-cpp", "libminizip-ng.so": "minizip-ng",
    "libImath-": "imath",
}


def environment():
    env = os.environ.copy()
    for name in list(env):
        if name.startswith("OMAVECTOR_GRAB") or name in ("LD_PRELOAD", "LD_LIBRARY_PATH", "LD_AUDIT",
                "QT_PLUGIN_PATH", "QT_QPA_PLATFORM_PLUGIN_PATH", "QML_IMPORT_PATH", "QML2_IMPORT_PATH"):
            env.pop(name)
    env["LC_ALL"] = "C"
    return env


def run(args):
    result = subprocess.run(list(map(str, args)), env=environment(), capture_output=True,
                            text=True, timeout=60)
    if result.returncode:
        raise RuntimeError(f"{Path(str(args[0])).name} failed: {result.stderr.strip() or result.stdout.strip()}")
    return result.stdout


def digest(path):
    value = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(chunk)
    return value.hexdigest()


def libraries(binary):
    output = run(["ldd", binary])
    if "not found" in output:
        raise RuntimeError("Unresolved runtime libraries:\n" + output)
    found = {}
    for line in output.splitlines():
        match = re.match(r"\s*(\S+)\s+=>\s+(.+?)\s+\(0x[0-9a-f]+\)", line)
        if match:
            found[match[1]] = Path(match[2]).resolve(strict=True)
    if not found:
        raise RuntimeError("No dynamic runtime dependencies were found in this executable.")
    return found


def bundled_owner(soname):
    return next((owner for prefix, owner in BUNDLED.items() if soname.startswith(prefix)), None)


def copy_file(source, destination, executable=False):
    source, destination = Path(source), Path(destination)
    if not source.is_file():
        raise RuntimeError(f"Required package input is missing: {source}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, destination)
    destination.chmod(0o755 if executable else 0o644)


def probe(binary):
    with tempfile.TemporaryDirectory(prefix="omavector-stage-probe-") as folder:
        base = Path(folder)
        env = environment()
        for name in ("config", "data", "runtime", "cache"):
            (base / name).mkdir(mode=0o700)
        env.update(XDG_CONFIG_HOME=str(base / "config"), XDG_DATA_HOME=str(base / "data"),
                   XDG_CACHE_HOME=str(base / "cache"), XDG_RUNTIME_DIR=str(base / "runtime"), QT_QPA_PLATFORM="offscreen",
                   QT_QPA_PLATFORMTHEME="", QT_QUICK_BACKEND="software", LC_ALL="C.UTF-8")
        script = "print(JSON.stringify({hasSkia:backend.hasSkia,version:backend.version,colour:backend.colorSettings}))"
        result = subprocess.run([str(binary), "-e", script], env=env, capture_output=True,
                                text=True, timeout=30)
        noise = result.stderr.strip()
        if result.returncode:
            raise RuntimeError(f"Staged application probe exited with status {result.returncode}: "
                               + (noise or "it produced no diagnostics."))
        # Qt, Mesa and fontconfig describe the build host, not the staged package.
        # Report what they said and judge the probe on the summary it returned.
        if noise:
            print("Staged application probe warnings:", *noise.splitlines(), sep="\n  ", file=sys.stderr)
        try:
            value = json.loads(result.stdout)
        except ValueError:
            raise RuntimeError("Staged application did not report a runtime summary. It printed: "
                               + (result.stdout.strip() or "nothing.")) from None
        if not isinstance(value, dict) or not isinstance(value.get("colour"), dict):
            raise RuntimeError("Staged application returned an invalid colour report.")
        if value["colour"]["error"]:
            raise RuntimeError("Staged colour processor failed: " + value["colour"]["error"])
        return value


def copy_notices(payload, prefixes, owners, has_skia, skia_dir):
    notices = payload / "usr/share/licenses/omavector"
    for owner in sorted(owners):
        candidates = [prefix / "share/licenses" / owner for prefix in prefixes]
        candidates.append(Path("/usr/share/licenses") / owner)
        origin = next((p for p in candidates if p.is_dir()), None)
        if origin is None:
            raise RuntimeError(f"Missing notices for bundled {owner}. Supply its dependency prefix.")
        files = sorted(p for p in origin.rglob("*") if p.is_file())
        if not files:
            raise RuntimeError(f"Empty licence directory for bundled {owner}: {origin}")
        for path in files:
            copy_file(path, notices / "runtime" / owner / path.relative_to(origin))
    for source, name in [
        (ROOT / "src/icons/LICENSE.lucide", "LICENSE.lucide"),
        (ROOT / "assets/hyphen/README_hyph_en_GB.txt", "hyph_en_GB.txt"),
        (ROOT / "assets/hyphen/README_hyph_en_US.txt", "hyph_en_US.txt"),
    ]:
        copy_file(source, notices / name)
    if (ROOT / "LICENSE").is_file():
        copy_file(ROOT / "LICENSE", notices / "LICENSE")
    else:
        (notices / "APPLICATION-LICENSE.txt").write_text(
            "No LICENSE file was found beside the sources.\n"
            "Third-party notices are included separately.\n")
    if has_skia:
        copy_file(skia_dir / "LICENSE", notices / "skia/LICENSE")
        count = 0
        for base in (skia_dir / "third_party", skia_dir / "modules/skcms"):
            if not base.is_dir():
                raise RuntimeError(f"Missing Skia source notices: {base}")
            for directory, folders, filenames in os.walk(base):
                folders[:] = [name for name in folders if name not in (".git", "out", "node_modules", ".cache")]
                for name in sorted(filenames):
                    if not name.upper().startswith(("LICENSE", "COPYING", "COPYRIGHT", "NOTICE", "PATENTS")):
                        continue
                    source = Path(directory) / name
                    if not source.is_file() or source.stat().st_size > 4 * 1024 * 1024:
                        raise RuntimeError(f"Invalid Skia notice: {source}")
                    copy_file(source, notices / "skia" / source.relative_to(skia_dir))
                    count += 1
        (notices / "skia/README.txt").write_text(
            f"Skia and {count} notice files from its dependency source tree are included.\n"
            "This conservative notice collection also covers components not enabled\n"
            "in this particular build. It is not a list of linked components.\n")


def publish(source, destination):
    libc = ctypes.CDLL(None, use_errno=True)
    try:
        rename = libc.renameat2
    except AttributeError as exc:
        raise RuntimeError("Atomic staging requires Linux renameat2 support.") from exc
    rename.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint]
    rename.restype = ctypes.c_int
    if rename(-100, os.fsencode(source), -100, os.fsencode(destination), 1):
        raise OSError(ctypes.get_errno(), "Cannot publish package root without replacing the destination", str(destination))


def stage(binary, destination, prefixes, skia_dir):
    if platform.system() != "Linux":
        raise RuntimeError("This package staging tool currently targets Linux.")
    for tool in ("ldd", "readelf", "patchelf"):
        if not shutil.which(tool):
            raise RuntimeError(f"Required staging tool is missing: {tool}")
    binary = binary.resolve(strict=True)
    destination = destination.absolute()
    if destination.exists() or destination.is_symlink():
        raise RuntimeError("The destination must be a new directory; existing files are never replaced.")
    if not destination.parent.is_dir():
        raise RuntimeError("The destination's parent directory must already exist.")
    original_hash = digest(binary)
    dependencies = libraries(binary)
    if not any(name.startswith("libOpenColorIO.so") for name in dependencies):
        raise RuntimeError("This executable does not link the required OpenColorIO runtime.")
    for name, path in dependencies.items():
        if not bundled_owner(name) and not path.is_relative_to(Path("/usr/lib")):
            raise RuntimeError(f"Unexpected non-system dependency {name}: {path}. Add an explicit packaging policy for it.")
    temporary = Path(tempfile.mkdtemp(prefix=".omavector-stage-", dir=destination.parent))
    complete = False
    try:
        program = temporary / "usr/bin/omavector"
        private = temporary / "usr/lib/omavector"
        copy_file(binary, program, True)
        private.mkdir(parents=True)
        runtimes, owners = [], set()
        for name, source in sorted(dependencies.items()):
            owner = bundled_owner(name)
            if not owner:
                continue
            target = private / name
            copy_file(source, target, True)
            run(["patchelf", "--set-rpath", "$ORIGIN", target])
            owners.add(owner)
            runtimes.append({"soname": name, "component": owner, "sourceFile": source.name,
                             "sourceSha256": digest(source), "sha256": digest(target)})
        run(["patchelf", "--set-rpath", "$ORIGIN/../lib/omavector", program])
        resolved = libraries(program)
        for name, path in resolved.items():
            if bundled_owner(name) and path.parent != private:
                raise RuntimeError(f"Bundled dependency resolved outside this package: {name}: {path}")
            if not bundled_owner(name) and not path.is_relative_to(Path("/usr/lib")):
                raise RuntimeError(f"Staged executable retains a development dependency: {name}: {path}")
        needed = set()
        for elf in [program, *private.iterdir()]:
            dynamic = run(["readelf", "-d", elf])
            for name in re.findall(r"\(NEEDED\).*?\[(.*?)\]", dynamic):
                if "/" in name:
                    raise RuntimeError(f"Absolute dependency in {elf.name}: {name}")
                if not bundled_owner(name):
                    needed.add(name)
            expected = "$ORIGIN/../lib/omavector" if elf == program else "$ORIGIN"
            if run(["patchelf", "--print-rpath", elf]).strip() != expected:
                raise RuntimeError(f"Unexpected runtime search path in {elf.name}")
        details = probe(program)
        copy_notices(temporary, prefixes, owners, details["hasSkia"], skia_dir)
        copy_file(ROOT / "pkgbuild/omavector.desktop", temporary / "usr/share/applications/omavector.desktop")
        copy_file(ROOT / "pkgbuild/omavector.svg", temporary / "usr/share/icons/hicolor/scalable/apps/omavector.svg")
        documentation = temporary / "usr/share/doc/omavector"
        documentation.mkdir(parents=True, exist_ok=True)
        copy_file(ROOT / "docs/CLI.md", documentation / "CLI.md")
        skill = temporary / "usr/share/omavector/skills/omavector"
        for relative in ("SKILL.md", "references/cli.md"):
            copy_file(ROOT / "skills/omavector" / relative, skill / relative)
        manifest = {"format": "omavector-runtime", "version": 1, "architecture": platform.machine(),
                    "application": details, "sourceBinarySha256": original_hash,
                    "binarySha256": digest(program), "privateLibraries": runtimes,
                    "directSystemLibraries": sorted(needed),
                    "systemLibraries": sorted(name for name in resolved if not bundled_owner(name))}
        provenance = binary.parent / "build-provenance.json"
        if provenance.is_file():
            build_record = json.loads(provenance.read_text())
            if build_record.get("binarySha256") != original_hash:
                raise RuntimeError("Build provenance does not match this binary; rebuild before staging.")
            # The shipped record names source and dependency files relative to the
            # source tree, never by where the tree stood on the build machine.
            shipped = documentation / "build-provenance.json"
            text = provenance.read_text().replace(str(ROOT) + "/", "").replace(str(ROOT), ".")
            text = re.sub(r"/home/[^/\"\s]+/(?:Projects/omavector/)?", "", text)
            shipped.write_text(text)
            os.chmod(shipped, 0o644)
            manifest["buildProvenanceSha256"] = digest(shipped)
        manifest["agentSkillFiles"] = {str(path.relative_to(temporary)): digest(path)
                                       for path in sorted(skill.rglob("*")) if path.is_file()}
        notices = temporary / "usr/share/licenses/omavector"
        manifest["licenceNotices"] = {str(path.relative_to(temporary)): digest(path)
                                      for path in sorted(notices.rglob("*")) if path.is_file()}
        (documentation / "runtime.json").write_text(json.dumps(manifest, indent=2) + "\n")
        (documentation / "STAGING.txt").write_text(
            "OmaVector package root. Its colour libraries live in usr/lib/omavector.\n"
            "The executable and each private library resolve them relative to themselves.\n"
            "Qt, image plugins, fonts and platform libraries remain declared system dependencies.\n"
            "No project checkout is required at runtime.\n"
            "runtime.json records the checked libraries, versions and hashes. The probe\n"
            "uses an isolated profile and does not change installed applications or user data.\n")
        if digest(binary) != original_hash:
            raise RuntimeError("The input executable changed while staging. Rebuild and retry.")
        temporary.chmod(0o755)
        publish(temporary, destination)
        complete = True
        return {"destination": str(destination), "privateLibraries": len(runtimes),
                "hasSkia": details["hasSkia"], "version": details["version"]}
    finally:
        if not complete:
            shutil.rmtree(temporary, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path, help="new local package root (never installed or overwritten)")
    parser.add_argument("--binary", type=Path, default=ROOT / "build/omavector")
    parser.add_argument("--runtime-prefix", type=Path, action="append", default=[])
    parser.add_argument("--skia-dir", type=Path, default=Path(os.environ.get("SKIA_DIR", str(Path.home() / "Projects/skia"))))
    args = parser.parse_args()
    prefixes = [p.resolve() for p in args.runtime_prefix]
    if os.environ.get("OMACOLOR_PREFIX"):
        prefixes.append(Path(os.environ["OMACOLOR_PREFIX"]).resolve())
    prefixes.append(ROOT / "build-deps/usr")
    try:
        print(json.dumps(stage(args.binary, args.destination, prefixes, args.skia_dir.resolve())))
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as exc:
        print(f"Staging failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
