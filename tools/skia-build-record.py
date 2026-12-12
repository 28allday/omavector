#!/usr/bin/env python3
"""Record source, tool and header inputs for an actual pinned Skia rebuild.

This is build evidence, not a claim that host packages or compiler bootstrap
are reproducible. No existing archive is certified without a begin/finish run.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess


def run(*args, cwd=None):
    return subprocess.check_output(args, cwd=cwd, text=True, stderr=subprocess.PIPE).strip()


def digest(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as source:
        for chunk in iter(lambda: source.read(1024*1024), b''):
            h.update(chunk)
    return h.hexdigest()


def capture(source, build, patch=None):
    records = {}
    for repository in [source] + sorted((source/'third_party/externals').iterdir()):
        if not (repository/'.git').exists():
            continue
        revision = run('git', 'rev-parse', 'HEAD', cwd=repository)
        status = run('git', 'status', '--porcelain', '--untracked-files=no', cwd=repository)
        records[str(repository.relative_to(source))] = {'revision': revision, 'status': status,
            'patchSha256': hashlib.sha256(run('git', 'diff', '--binary', 'HEAD', cwd=repository).encode()).hexdigest()}
    if patch and run('git', 'diff', '--binary', 'HEAD', cwd=source) != patch.read_text().strip():
        raise RuntimeError('Skia tracked changes differ from the exact supplied patch.')
    if records['.']['status'] and not patch:
        raise RuntimeError('Pinned Skia source has tracked modifications; use a clean checkout.')
    inputs = run('ninja', '-C', str(build), '-t', 'inputs', 'skia', 'skshaper', 'skparagraph', 'svg').splitlines()
    files = {}
    for name in inputs:
        path = (build/name).resolve()
        if path.is_file() and not path.is_relative_to(build):
            files[str(path)] = digest(path)
    tools = {}
    for name in ('clang', 'clang++', 'ninja'):
        path = Path(shutil.which(name)).resolve(strict=True)
        tools[name] = {'path': str(path), 'sha256': digest(path), 'version': run(name, '--version').splitlines()[0]}
    tools['gn'] = {'path': str(source/'bin/gn'), 'sha256': digest(source/'bin/gn')}
    packages = run('pacman', '-Q').splitlines() if shutil.which('pacman') else run('dpkg-query', '-W').splitlines() if shutil.which('dpkg-query') else []
    return {'repositories': records, 'inputs': files, 'tools': tools,
            **({'allowedPatchSha256': digest(patch)} if patch else {}),
            'arguments': (build/'args.gn').read_text(),
            'systemPackages': packages,
            'commandsSha256': hashlib.sha256(run('ninja', '-C', str(build), '-t', 'commands', 'skia', 'skshaper', 'skparagraph', 'svg').encode()).hexdigest()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('phase', choices=('begin', 'finish', 'verify'))
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--patch', type=Path, help='Exact tracked patch applied to an isolated source copy')
    args = parser.parse_args()
    source, build = args.source.resolve(strict=True), args.build.resolve(strict=True)
    pending, manifest = build/'.omavector-skia-inputs.json', build/'omavector-skia-build.json'
    if args.phase == 'begin':
        manifest.unlink(missing_ok=True)
        pending.write_text(json.dumps(capture(source, build, args.patch), indent=2, sort_keys=True)+'\n')
    elif args.phase == 'finish':
        before = json.loads(pending.read_text())
        if before != capture(source, build, args.patch):
            raise RuntimeError('Skia inputs changed during the build; no build record was produced.')
        headers = {}
        for line in run('ninja', '-C', str(build), '-t', 'deps').splitlines():
            if not line.startswith('    '):
                continue
            path = (build/line.strip()).resolve()
            if path.is_file(): headers[str(path)] = digest(path)
        data = {'format': 'omavector-skia-build', 'version': 1, 'inputs': before,
                'compilerDependencies': headers,
                'archives': {p.name: digest(p) for p in sorted(build.glob('*.a'))}}
        manifest.write_text(json.dumps(data, indent=2, sort_keys=True)+'\n')
        pending.unlink()
        print(f'Recorded {len(data["archives"])} archives and {len(headers)} compiler dependencies.')
    else:
        data = json.loads(manifest.read_text())
        if data['inputs'] != capture(source, build, args.patch):
            raise RuntimeError('Skia source, build tools or host package inputs changed.')
        for path, expected in data['compilerDependencies'].items():
            if digest(path) != expected: raise RuntimeError(f'Changed compiler input: {path}')
        for name, expected in data['archives'].items():
            if digest(build/name) != expected: raise RuntimeError(f'Changed archive: {name}')
        print('Skia build inputs and output hashes match.')


if __name__ == '__main__':
    main()
