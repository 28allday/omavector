#!/usr/bin/env python3
"""Record and verify the concrete inputs to a local qmake application build."""
import argparse
import hashlib
import json
from pathlib import Path
import platform
import re
import shlex
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def run(args, cwd=ROOT):
    return subprocess.check_output(list(map(str, args)), cwd=cwd, text=True, stderr=subprocess.PIPE).strip()


def optional(args, fallback='', cwd=ROOT):
    """Metadata from a tool that need not be there: a source tarball has no
    git history, and git refuses a checkout owned by another user (a
    container build). Record what is available rather than failing the build."""
    try:
        return run(args, cwd=cwd)
    except (subprocess.CalledProcessError, OSError):
        return fallback


def sha(path):
    digest = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def inputs(build):
    # Include headers, QML and resource inputs as well as translation units.
    # Documentation and build outputs do not affect this binary.
    files = [p for folder in ('src', 'assets')
             for p in (ROOT / folder).rglob('*') if p.is_file()]
    files += list(ROOT.glob('*.pri')) + [ROOT / 'omavector.pro']
    result = {'sourceFiles': {str(p.relative_to(ROOT)): sha(p) for p in sorted(set(files))}}
    makefile = (build / 'Makefile').read_text()
    result['makefileSha256'] = sha(build / 'Makefile')
    # qmake omits platform headers from its dependency list. Fingerprint the
    # available SDK include trees (a conservative superset of used headers),
    # including the compiler's own intrinsic headers, on both sides of a build.
    header_roots = {Path('/usr/include')}
    for flag in shlex.split(re.search(r'^INCPATH\s*=\s*(.*)$', makefile, re.M).group(1)):
        if flag.startswith('-I') and Path(flag[2:]).is_absolute() and not flag[2:].startswith(str(ROOT)):
            header_roots.add(Path(flag[2:]))
    compiler = shlex.split(re.search(r'^CXX\s*=\s*(.*)$', makefile, re.M).group(1))
    intrinsic = optional(compiler + ['-print-file-name=include'])
    if intrinsic and Path(intrinsic).is_absolute(): header_roots.add(Path(intrinsic))
    roots = [p for p in sorted(header_roots) if p.is_dir() and not any(p != q and p.is_relative_to(q) for q in header_roots)]
    headers = {p for root in roots for p in root.rglob('*') if p.is_file()}
    result['systemHeaderFiles'] = {str(p): sha(p) for p in sorted(headers)}
    result['buildTools'] = {}
    for name in ('c++', 'gcc', 'g++', 'ld', 'make', 'qmake6', 'qmake', 'moc', 'rcc'):
        path = shutil.which(name)
        if path:
            resolved = Path(path).resolve()
            result['buildTools'][name] = {'path': str(resolved), 'sha256': sha(resolved)}
    result['osRelease'] = Path('/etc/os-release').read_text() if Path('/etc/os-release').is_file() else ''
    result['flags'] = {name: re.search(r'^' + name + r'\s*=\s*(.*)$', makefile, re.M).group(1)
                       for name in ('CC', 'CXX', 'CFLAGS', 'CXXFLAGS', 'LFLAGS', 'DEFINES', 'INCPATH', 'LIBS')
                       if re.search(r'^' + name + r'\s*=', makefile, re.M)}
    link_flags = shlex.split(result['flags'].get('LIBS', ''))
    archives = sorted({flag for flag in link_flags if flag.endswith('.a') and Path(flag).is_absolute()})
    result['staticLibraries'] = {name: sha(name) for name in archives}
    prefixes = {Path(flag[2:]).parent for flag in link_flags if flag.startswith('-L')}
    result['dependencyMetadata'] = {str(p): {'sha256': sha(p), 'version': match.group(1)}
                                    for prefix in sorted(prefixes)
                                    for p in sorted((prefix / 'lib/pkgconfig').glob('*.pc'))
                                    if (match := re.search(r'^Version:\s*(.+)$', p.read_text(), re.M))}
    # Keep source origins and notices beside archive hashes. These describe the
    # available source tree; they do not prove how a pre-existing archive was built.
    include_dirs = [(build / flag[2:]).resolve() for flag in shlex.split(result['flags'].get('INCPATH', ''))
                    if flag.startswith('-I')]
    result['staticSourceRecords'] = {}
    for folder in sorted({Path(name).parent for name in archives}):
        record = {'buildFiles': {name: {'sha256': sha(folder / name), 'text': (folder / name).read_text()}
                                for name in ('args.gn', 'omavector-skia-revision.txt') if (folder / name).is_file()}}
        if (folder / 'omavector-skia-revision.txt').is_file():
            source = next((p for p in include_dirs if (p / 'include/core/SkCanvas.h').is_file()), None)
            if source:
                record.update(sourceDirectory=str(source), revision=optional(['git', 'rev-parse', 'HEAD'], cwd=source),
                              sourceStatus=optional(['git', 'status', '--porcelain', '--untracked-files=no'], cwd=source),
                              trackedPatchSha256=hashlib.sha256(optional(['git', 'diff', '--binary', 'HEAD'], cwd=source).encode()).hexdigest())
                record['sourceFiles'] = {name: sha(source / name) for name in ('DEPS', 'LICENSE', 'BUILD.gn') if (source / name).is_file()}
        evidence = folder / 'omavector-skia-build.json'
        if evidence.is_file():
            verified = json.loads(evidence.read_text())
            for name, expected in verified['archives'].items():
                if sha(folder / name) != expected:
                    raise RuntimeError('Skia archive differs from its rebuild record: ' + name)
            record['buildEvidence'] = verified
            record['buildEvidenceSha256'] = sha(evidence)
        result['staticSourceRecords'][str(folder)] = record
    result['dependencyNotices'] = {str(p): sha(p) for prefix in sorted(prefixes)
                                   for p in sorted((prefix / 'share/licenses').rglob('*')) if p.is_file()}
    origins = ROOT / 'build-deps/package-urls.txt'
    if origins.is_file() and any(prefix.is_relative_to(ROOT / "build-deps") for prefix in prefixes):
        result['dependencyDownloadRecord'] = {'sha256': sha(origins), 'urls': origins.read_text().splitlines()}
    return result


def publish(path, data):
    temp = path.with_suffix(path.suffix + '.tmp')
    temp.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')
    temp.replace(path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('phase', choices=('begin', 'finish', 'verify'))
    parser.add_argument('--build', type=Path, default=ROOT / 'build')
    args = parser.parse_args()
    build = args.build.resolve(strict=True)
    state = build / '.build-inputs.json'
    manifest = build / 'build-provenance.json'
    if args.phase == 'begin':
        # A failed new build must never leave an older successful-build record.
        manifest.unlink(missing_ok=True)
        captured = inputs(build)
        compiler = shlex.split(captured['flags'].get('CXX', 'c++'))
        qmake = shutil.which('qmake6') or shutil.which('qmake')
        if not qmake:
            raise SystemExit('qmake6 or qmake is required to record build provenance.')
        publish(state, {'format': 'omavector-build-provenance', 'version': 1,
                        'revision': optional(['git', 'rev-parse', 'HEAD'], 'unknown'),
                        'sourceStatus': optional(['git', 'status', '--porcelain', '--', 'src', 'assets', '*.pri', '*.pro']),
                        'architecture': platform.machine(),
                        'tools': {'compiler': run(compiler + ['--version']).splitlines()[0],
                                  'qmake': run([qmake, '-v']), 'linker': run(['ld', '--version']).splitlines()[0]},
                        'inputs': captured})
    elif args.phase == 'finish':
        data = json.loads(state.read_text())
        if data['inputs'] != inputs(build):
            raise SystemExit('Build inputs changed during compilation; rebuild before recording provenance.')
        binary = build / 'omavector'
        data['binarySha256'] = sha(binary)
        libraries = run(['ldd', binary])
        if 'not found' in libraries:
            raise SystemExit('Cannot record a binary with unresolved runtime dependencies.')
        data['runtimeLibraries'] = {}
        packages = {}
        for soname, source in re.findall(r'^\s*(\S+) => (.+?) \(0x', libraries, re.M):
            path = Path(source).resolve(strict=True)
            entry = {'path': str(path), 'sha256': sha(path)}
            # Record installed package versions where an owner exists; private
            # development-prefix versions are recorded from pkg-config above.
            try:
                owner = run(['pacman', '-Qqo', path])
                entry['package'] = run(['pacman', '-Q', owner])
                if owner not in packages:
                    # pacman's installed metadata supplies the licence and
                    # upstream URL, without guessing from a soname.
                    packages[owner] = optional(['pacman', '-Qi', owner])
                entry['packageRecord'] = owner
            except (subprocess.CalledProcessError, FileNotFoundError):
                pass
            data['runtimeLibraries'][soname] = entry
        data['systemPackageRecords'] = packages
        publish(manifest, data)
        state.unlink()
        print(manifest)
    else:
        data = json.loads(manifest.read_text())
        if data['binarySha256'] != sha(build / 'omavector') or data['inputs'] != inputs(build):
            raise SystemExit('The binary or its recorded build inputs changed; rebuild before release.')
        for entry in data['runtimeLibraries'].values():
            if entry['sha256'] != sha(entry['path']):
                raise SystemExit('A runtime dependency changed; rebuild before release.')
        print('Build inputs, binary and runtime fingerprints match.')


if __name__ == '__main__':
    main()
