#!/usr/bin/env python3
"""Check the floor ratchet for idfxx dependency floors.

Every idfxx dependency in a manifest has a floor (`version: "^1.2.0"`) and an
`override_path` to the dependency in this repository. The rule: when a component's own
version is bumped, every idfxx dependency floor in its manifest, and in the manifests of
its examples, equals the dependency's current in-tree version. A floor then equals the
version that the component was built and tested against at its release.

A component is bumped when the `version` in its `idf_component.yml` differs from the
version at the reference, or when it has no manifest at the reference. The reference is the
latest tag that matches `v*` and is reachable from HEAD. The `--since` option sets another
reference. The script finds a component at the reference by name anywhere under
`components/`, so it works when the area layout differs. It never checks out a tree.

Only floors of the form `^X.Y.Z` are checked and rewritten. A dependency on an in-tree
component in any other form (`>=`, `*`, an exact version, a pre-release) is reported and
left alone. Dependencies on components outside idfxx are not checked.

With `--fix`, the script rewrites each violating floor in place. It edits only the version
string, so the formatting, comments and quoting of the manifest stay as they are.

Exit status: 0 when every floor is as expected (or was fixed), 1 when a floor is a
violation (and is not fixed) or on an error.
"""

import argparse
import glob
import os
import re
import subprocess
import sys
from dataclasses import dataclass

import yaml

NAMESPACE = 'cleishm'
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CARET_RE = re.compile(r'^\^(\d+\.\d+\.\d+)$')
VERSION_RE = re.compile(r'''\bversion\s*:\s*(?P<q>["']?)(?P<v>[^"'\s,}#]+)(?P=q)''')


def git(*args: str) -> str:
    proc = subprocess.run(['git', '-C', REPO, *args], stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True)
    if proc.returncode != 0:
        raise SystemExit(f'git {" ".join(args)} failed: {proc.stderr.strip()}')
    return proc.stdout


def rel(path: str) -> str:
    return os.path.relpath(path, REPO)


# --- Components in this repository ---------------------------------------------------------------


def find_components() -> dict[str, tuple[str, str]]:
    """Map component name -> (directory, version) for the components in the tree."""
    components: dict[str, tuple[str, str]] = {}
    pattern = os.path.join(REPO, 'components', '*', '*', 'idf_component.yml')
    for manifest_path in sorted(glob.glob(pattern)):
        d = os.path.dirname(manifest_path)
        name = os.path.basename(d)
        if name in components:
            raise SystemExit(f'Component {name} is in both {components[name][0]} and {d}')
        with open(manifest_path) as f:
            manifest = yaml.safe_load(f) or {}
        components[name] = (d, str(manifest.get('version', '')))
    return components


def find_example_manifests(component_dir: str) -> list[str]:
    found = glob.glob(os.path.join(component_dir, 'examples', '**', 'idf_component.yml'),
                      recursive=True)
    return sorted(p for p in found
                  if not any(part == 'managed_components' or part.startswith('build')
                             for part in os.path.relpath(p, component_dir).split(os.sep)))


# --- Reference -----------------------------------------------------------------------------------


def reference_versions(ref: str) -> dict[str, str]:
    """Map component name -> manifest version at `ref`, for every component manifest there."""
    versions: dict[str, str] = {}
    for path in git('ls-tree', '-r', '--name-only', ref, '--', 'components').splitlines():
        parts = path.split('/')
        if parts[-1] != 'idf_component.yml' or 'examples' in parts or len(parts) < 3:
            continue
        name = parts[-2]
        manifest = yaml.safe_load(git('show', f'{ref}:{path}')) or {}
        versions[name] = str(manifest.get('version', ''))
    return versions


# --- Floors --------------------------------------------------------------------------------------


@dataclass
class Floor:
    path: str
    line: int  # 1-based line of the version string
    dep: str
    spec: str


def manifest_floors(path: str, components: dict[str, tuple[str, str]]) -> list[Floor]:
    """The floors of the in-tree idfxx dependencies in a manifest, with their line numbers."""
    with open(path) as f:
        text = f.read()
    manifest = yaml.safe_load(text) or {}
    lines = text.splitlines()
    floors = []
    for key, value in (manifest.get('dependencies') or {}).items():
        match = re.fullmatch(rf'{NAMESPACE}/(idfxx_[a-z0-9_]+)', key)
        if not match or match.group(1) not in components:
            continue
        if not isinstance(value, dict) or not value.get('override_path'):
            continue
        spec = str(value.get('version', ''))
        # Find the key line, then the version in the key line or in its more indented block.
        key_re = re.compile(rf'^(\s*)["\']?{re.escape(key)}["\']?\s*:(.*)$')
        found = None
        for i, line in enumerate(lines):
            m = key_re.match(line)
            if not m:
                continue
            indent = len(m.group(1))
            candidates = [(i, m.group(2))]
            for j in range(i + 1, len(lines)):
                nxt = lines[j]
                if nxt.strip() and not nxt.lstrip().startswith('#') and \
                        len(nxt) - len(nxt.lstrip()) <= indent:
                    break
                candidates.append((j, nxt))
            for j, content in candidates:
                v = VERSION_RE.search(content)
                if v and v.group('v') == spec:
                    found = j
                    break
            break
        if found is None:
            raise SystemExit(f'{rel(path)}: cannot find the version line of {key}')
        floors.append(Floor(path, found + 1, match.group(1), spec))
    return floors


def rewrite(path: str, edits: list[tuple[int, str, str]]) -> None:
    """Replace the version string on each (line, old, new) edit."""
    with open(path) as f:
        lines = f.read().splitlines(keepends=True)
    for line, old, new in edits:
        text = lines[line - 1]
        m = VERSION_RE.search(text)
        assert m and m.group('v') == old, f'{rel(path)}:{line}: unexpected text'
        lines[line - 1] = text[:m.start('v')] + new + text[m.end('v'):]
    with open(path, 'w') as f:
        f.write(''.join(lines))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('components', nargs='*',
                        help='components to check, with or without the idfxx_ prefix '
                             '(default: all)')
    parser.add_argument('--since', metavar='REF',
                        help='reference to compare versions with (default: the latest v* tag)')
    parser.add_argument('--fix', action='store_true',
                        help='rewrite the violating ^X.Y.Z floors in place')
    args = parser.parse_args()

    components = find_components()
    selected = []
    for c in args.components:
        name = c if c.startswith('idfxx_') else f'idfxx_{c}'
        if name not in components:
            raise SystemExit(f'No component named {name}')
        selected.append(name)

    ref = args.since or git('describe', '--tags', '--abbrev=0', '--match', 'v*').strip()
    previous = reference_versions(ref)
    bumped = sorted(n for n, (_, version) in components.items()
                    if (not selected or n in selected) and previous.get(n) != version)
    print(f'Reference: {ref}')
    print(f'Bumped components ({len(bumped)}): {", ".join(bumped) or "none"}')

    violations = 0
    fixed = 0
    for name in bumped:
        directory = components[name][0]
        manifests = [os.path.join(directory, 'idf_component.yml')]
        manifests += find_example_manifests(directory)
        for path in manifests:
            edits = []
            for floor in manifest_floors(path, components):
                expected = components[floor.dep][1]
                match = CARET_RE.match(floor.spec)
                where = f'{rel(path)}:{floor.line}'
                if not match:
                    violations += 1
                    print(f'{where}: {floor.dep} floor {floor.spec}, expected ^{expected} '
                          f'(not a ^X.Y.Z floor, left alone)')
                elif match.group(1) != expected:
                    if args.fix:
                        edits.append((floor.line, floor.spec, f'^{expected}'))
                        fixed += 1
                        print(f'{where}: {floor.dep} floor {floor.spec} -> ^{expected}')
                    else:
                        violations += 1
                        print(f'{where}: {floor.dep} floor {floor.spec}, expected ^{expected}')
            if edits:
                rewrite(path, edits)

    if args.fix:
        print(f'Fixed {fixed} floors, {violations} not fixable.')
    elif violations:
        print(f'{violations} floors differ from the in-tree versions. '
              f'Run `just update-floors` to fix them.')
    else:
        print('All floors match the in-tree versions.')
    sys.exit(1 if violations else 0)


if __name__ == '__main__':
    main()
